#!/usr/bin/env python3
"""Builds launcher/out/kit: everything a player's PC needs to turn their own disc into the game.

Run from anywhere after a normal game build:  python launcher/make_kit.py
The kit holds the runtime as it is in tools/PS2Recomp/ps2xRuntime, i.e. with every patch of
tools/apply_runtime_patches.py already applied, as ready-made libraries plus the headers and the three source
files that need something from the disc. Nothing made from the disc goes into the kit (checked at the end).

  kit/toolchain   portable GCC, ninja, Python (+ licences)
  kit/haven       ps2_recomp, installer scripts, recompiler settings, patches for the generated game code
  kit/runtime     headers, sources, libraries and DLLs
"""
import ast, hashlib, json, os, re, shutil, subprocess, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
PS2 = TOOLS / "PS2Recomp"
RT = PS2 / "ps2xRuntime"
BUILD = PS2 / "build-game"
UCRT = Path(os.environ.get("UCRT64", "C:/msys64/ucrt64"))
PACMAN = UCRT.parent / "usr/bin/pacman.exe"
OUT = ROOT / "launcher/out/kit"
RDEPS = PS2 / "build-mingw/_deps"
VERSION = (ROOT / "launcher/VERSION").read_text().strip()

# Made from the disc: never shipped, made again on the player's PC (or not needed there).
GAME_MADE = {
    "ps2_recompiled_functions.h", "ps2_recompiled_stubs.h", "haven_dll_table.h",
    "haven_nusound2_rec.inl", "haven_vu1_terrain_gen.inl",
    # Optional speed-ups made from recordings; without them the runtime builds the same blocks itself at run time.
    "haven_vu1_aot.inl", "haven_vu1_seq.inl", "haven_vu1_blk.inl",
}
# Runtime sources that include one of those, so the player's PC compiles them.
LOCAL_SOURCES = ["src/main.cpp", "src/lib/ps2_debug_panel.cpp", "src/lib/ps2_audio_stream.cpp",
                 "src/lib/vu/ps2_vu1_core.cpp"]


def die(msg):
    sys.exit("make_kit: " + msg)


def copy(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def where(path):
    """Place of a project file inside kit/runtime, or None for system headers."""
    p = path.as_posix()
    for base, name in ((BUILD / "_deps", "deps"), (BUILD / "ThirdParty/ffmpeg-prefix/src/ffmpeg_external", "ffmpeg"),
                       (RT, "ps2xRuntime"), (PS2 / "ps2xIOP", "ps2xIOP")):
        b = base.as_posix() + "/"
        if p.lower().startswith(b.lower()):
            return name + "/" + p[len(b):]
    return None


def patches_for_generated_code():
    """The patches of apply_runtime_patches.py that edit the generated game code, taken over word for word."""
    src = (TOOLS / "apply_runtime_patches.py").read_text(encoding="utf-8")
    tree = ast.parse(src)
    lines = src.splitlines()
    out, names, used = [], [], set()
    seg = lambda n: "\n".join(lines[n.lineno - 1:n.end_lineno])
    for n in tree.body:
        if isinstance(n, ast.FunctionDef) and "recomp_output" in seg(n):
            names.append(n.name)
            used |= {x.id for x in ast.walk(n) if isinstance(x, ast.Name)}
            out.append(seg(n))
        elif "recomp_output" in seg(n) and not isinstance(n, ast.Expr):
            die("patch code outside a function touches recomp_output (line %d) - update make_kit.py" % n.lineno)
    tables = [seg(n) for n in tree.body if isinstance(n, ast.Assign) and len(n.targets) == 1
              and isinstance(n.targets[0], ast.Name) and n.targets[0].id in used and n.targets[0].id.startswith("_P")]
    if not names:
        die("no patches for the generated code found")
    return names, "\n".join([
        '"""Made by launcher/make_kit.py from tools/apply_runtime_patches.py - do not edit."""',
        "import re, sys", "from pathlib import Path", "", "rt = None", ""] + tables + [""] + out + ["",
        "def apply(workspace):",
        "    global rt",
        "    rt = Path(workspace) / 'tools/PS2Recomp/ps2xRuntime'   # only its position matters",
        "    return [(f.__name__, f()) for f in (%s,)]" % ", ".join(names), ""])


def ninja_deps():
    txt = subprocess.run([str(UCRT / "bin/ninja.exe"), "-C", str(BUILD), "-t", "deps"], capture_output=True,
                         text=True, check=True).stdout
    deps, cur = {}, None
    for l in txt.splitlines():
        if l and not l[0].isspace() and ": #deps" in l:
            cur = deps.setdefault(l.split(": #deps")[0].replace("\\", "/"), [])
        elif l.strip() and cur is not None:
            cur.append((BUILD / l.strip()).resolve() if not os.path.isabs(l.strip()) else Path(os.path.normpath(l.strip())))
    return deps


def needed_dlls():
    """The DLLs in game/ that Haven.exe really loads (directly or through another one)."""
    have = {f.name.lower(): f for f in (ROOT / "game").iterdir()}
    seen, todo = set(), ["haven.exe"]
    while todo:
        f = todo.pop()
        if f in seen or f not in have:
            continue
        seen.add(f)
        txt = subprocess.run([str(UCRT / "bin/objdump.exe"), "-p", str(have[f])], capture_output=True, text=True).stdout
        todo += [m.lower() for m in re.findall(r"DLL Name: (\S+)", txt)]
    return [have[f] for f in sorted(seen) if f.endswith(".dll")]


def copy_runtime():
    deps = ninja_deps()
    local_objs = ("ps2_audio_stream.cpp.obj", "ps2_vu1_core.cpp.obj")
    files = set()
    for obj, ds in deps.items():
        game = [d.name for d in ds if d.name in GAME_MADE]
        if "/ps2EntryRunner.dir/" in obj or obj.endswith(local_objs):
            files.update(ds)
        elif game:
            die("%s uses %s - add its source to LOCAL_SOURCES" % (obj, game))
    n = 0
    for f in sorted(files):
        w = where(f)
        if not w or f.name in GAME_MADE or "/src/runner/" in f.as_posix():
            continue
        copy(f, OUT / "runtime" / w)
        n += 1
    for s in LOCAL_SOURCES:
        copy(RT / s, OUT / "runtime/ps2xRuntime" / s)
    lib = OUT / "runtime/lib"
    for a in ("ps2xRuntime/libps2_runtime.a", "ps2xRuntime/librlImGui.a", "ps2xRuntime/libimgui.a",
              "ps2xIOP/libps2_iop.a", "_deps/raylib-build/raylib/libraylib.a"):
        copy(BUILD / a, lib / Path(a).name)
    subprocess.run([str(UCRT / "bin/ar.exe"), "d", str(lib / "libps2_runtime.a"), *local_objs], check=True)
    left = subprocess.run([str(UCRT / "bin/ar.exe"), "t", str(lib / "libps2_runtime.a")], capture_output=True, text=True).stdout
    if any(o in left for o in local_objs):
        die("libps2_runtime.a still holds disc-made code")
    for a in ("avcodec", "avformat", "avutil", "swresample", "swscale"):
        copy(BUILD / "ThirdParty/ffmpeg-prefix/src/ffmpeg_external/bin" / (a + ".lib"), lib / (a + ".lib"))
    for d in needed_dlls():
        copy(d, OUT / "runtime/dll" / d.name)
    # licences of what is built in
    lic = OUT / "licenses"
    for name, d in (("PS2Recomp", PS2), ("raylib", BUILD / "_deps/raylib-src"), ("imgui", BUILD / "_deps/imgui-src"),
                    ("rlImGui", BUILD / "_deps/rlimgui-src"), ("elfio", RDEPS / "elfio-src"), ("fmt", RDEPS / "fmt-src"),
                    ("libdwarf", RDEPS / "libdwarf-src"), ("nlohmann_json", RDEPS / "nlohmann_json-src"),
                    ("rabbitizer", RDEPS / "rabbitizer-src"), ("toml11", RDEPS / "toml11-src"), ("brotli", UCRT / "share/licenses/brotli"),
                    ("zlib", UCRT / "share/licenses/zlib"), ("ffmpeg", BUILD / "ThirdParty/ffmpeg-prefix/src/ffmpeg_external")):
        found = [f for f in d.iterdir() if f.is_file() and re.match(r"(licen[cs]e|copying)", f.name, re.I)]
        if not found and name == "ffmpeg":   # its download has none; LGPL 2.1 build (see FFMPEG_PREBUILT_URL in ps2xRuntime/CMakeLists.txt)
            copy(UCRT / "share/licenses/libiconv/COPYING.LIB", lic / "ffmpeg/COPYING.LGPLv2.1")
            url = re.search(r'FFMPEG_PREBUILT_TAG "([^"]+)"', (RT / "CMakeLists.txt").read_text(encoding="utf-8"))[1]
            (lic / "ffmpeg/SOURCE.txt").write_text("FFmpeg %s, LGPL shared build, unchanged, from\n"
                "https://github.com/System233/ffmpeg-msvc-prebuilt\nFFmpeg source: https://ffmpeg.org\n" % url)
            continue
        if not found:
            print("  ! no licence file found for", name)
        for f in found:
            copy(f, lic / name / f.name)
    bsd = ("Redistribution and use in source and binary forms, with or without\nmodification, are permitted provided that the following conditions are met:\n\n"
           "1. Redistributions of source code must retain the above copyright notice,\n   this list of conditions and the following disclaimer.\n\n"
           "2. Redistributions in binary form must reproduce the above copyright notice,\n   this list of conditions and the following disclaimer in the documentation\n   and/or other materials provided with the distribution.\n\n"
           "3. Neither the name of the copyright holder nor the names of its contributors\n   may be used to endorse or promote products derived from this software\n   without specific prior written permission.\n\n"
           'THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"\nAND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE\nIMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE\nDISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR\nANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES\n(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS\nOF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY\nTHEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING\nNEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN\nIF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.\n')
    for name, c in (("libwebp", "Copyright (c) 2010, Google Inc. All rights reserved."), ("libjxl", "Copyright (c) the JPEG XL Project Authors. All rights reserved.")):
        (lic / name).mkdir(parents=True, exist_ok=True)
        (lic / name / "LICENSE").write_text(c + "\n\n" + bsd, encoding="utf-8")
    print("  runtime: %d headers and sources" % n)


def package_files(name):
    out = subprocess.run([str(PACMAN), "-Qql", "mingw-w64-ucrt-x86_64-" + name], capture_output=True, text=True).stdout
    files = [l[len("/ucrt64/"):] for l in out.splitlines() if l.startswith("/ucrt64/") and not l.endswith("/")]
    if not files:
        die("package %s not installed" % name)
    return files


def copy_toolchain():
    tc = OUT / "toolchain"
    skip = re.compile(r"^share/(?!licenses/)|/(cc1|lto1|g\+\+-mapper-server)\.exe$|/install-tools/|^lib/python[\d.]+/"
                      r"(test|idlelib|tkinter|turtledemo|ensurepip|site-packages|lib2to3|pydoc_data|config-[^/]*)/|__pycache__|"
                      r"^lib/(cmake|pkgconfig)/|^bin/.*(gcov|gprof|dwp|windmc|gp-|elfedit|lto-dump|gfortran)|^lib/lib(python|tcl|tk)")
    n = 0
    for p in ("gcc", "binutils", "crt", "headers", "winpthreads", "libwinpthread", "libgcc", "libstdc++",
              "windows-default-manifest", "ninja", "python"):
        for f in package_files(p):
            if skip.search(f) or not (UCRT / f).is_file():
                continue
            copy(UCRT / f, tc / f); n += 1
    for p in ("gmp", "mpfr", "mpc", "isl", "zlib", "zstd", "libiconv", "gettext-runtime", "expat", "bzip2", "xz",
              "libffi", "openssl", "mpdecimal"):
        for f in package_files(p):
            if re.match(r"bin/[^/]*\.dll$|share/licenses/", f) and (UCRT / f).is_file():
                copy(UCRT / f, tc / f); n += 1
    print("  toolchain: %d files" % n)


def copy_scripts():
    h = OUT / "haven"
    for f in ("dll_link.py", "irx_recomp.py", "unrnc.py", "vucap/terrain_gen.py", "vucap/vudis.py"):
        copy(TOOLS / f, h / Path(f).name)
    copy(ROOT / "launcher/haven_setup.py", h / "haven_setup.py")
    copy(PS2 / "build-mingw/ps2xRecomp/ps2_recomp.exe", h / "ps2_recomp.exe")
    names, text = patches_for_generated_code()
    (h / "game_patches.py").write_text(text, encoding="utf-8")
    copy(ROOT / "work/config/haven.toml", h / "haven_us.toml")
    print("  patches run on the player's PC:", ", ".join(names))


def disc_list():
    """Size and SHA-1 of every file on the disc, so the installer can spot a bad copy."""
    cache = ROOT / "launcher/disc_files.json"
    if not cache.exists():
        files = {}
        base = ROOT / "extracted"
        for p in sorted(base.rglob("*")):
            rel = p.relative_to(base).as_posix()
            if not p.is_file() or rel.startswith(("mc0/", "mc1/")) or rel == "SLUS_205.17":
                continue
            with open(p, "rb") as f:
                files[rel.replace("SLUS_205.17.packed", "SLUS_205.17")] = [p.stat().st_size, hashlib.file_digest(f, "sha1").hexdigest()]
        cache.write_text(json.dumps(files, indent=0), encoding="utf-8")
    copy(cache, OUT / "haven/disc_files.json")


def check_clean():
    """Last look: nothing made from the disc may be in the kit."""
    bad = [p for p in OUT.rglob("*") if p.name in GAME_MADE or "runner" in p.parts]
    bad += [p for p in OUT.rglob("*") if p.suffix.lower() in (".dat", ".irx", ".elf", ".pss", ".iso")]
    if bad:
        die("disc-made files in the kit: " + ", ".join(map(str, bad[:5])))


def main():
    if OUT.exists():
        if OUT.parts[-3:] != ("launcher", "out", "kit"):
            die("unexpected output folder")
        shutil.rmtree(OUT)
    print("Building", OUT)
    copy_runtime(); copy_toolchain(); copy_scripts(); disc_list(); check_clean()
    # id: changes when the game has to be built again. toolchain: changes when the big download is needed.
    h, t = hashlib.sha256(), hashlib.sha256()
    files = sorted(p for p in OUT.rglob("*") if p.is_file())
    for p in files:
        part = p.relative_to(OUT).parts[0]
        if part != "licenses":
            x = t if part == "toolchain" else h
            x.update(p.relative_to(OUT).as_posix().encode()); x.update(p.read_bytes())
    (OUT / "kit.json").write_text(json.dumps({"game": "SLUS_205.17", "version": VERSION, "id": h.hexdigest()[:16],
                                              "toolchain": t.hexdigest()[:16],
                                              "made": time.strftime("%Y-%m-%d")}, indent=2))
    print("Done: %d files, %.0f MB" % (len(files), sum(p.stat().st_size for p in files) / 1e6))


main()
