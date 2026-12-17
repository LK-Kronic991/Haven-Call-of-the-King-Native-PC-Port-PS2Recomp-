#!/usr/bin/env python3
"""Haven PC installer: the player's own disc image -> a playable game. Runs with the kit's own Python.

  python kit/haven/haven_setup.py check   <disc.iso>
  python kit/haven/haven_setup.py install <disc.iso> --to <folder> [--jobs N] [--rebuild] [--keep-work]
  python kit/haven/haven_setup.py rebuild --to <folder>          (game files already unpacked)

  <folder>/game_data   files from the disc (SLUS_205.17 unpacked, the original kept as SLUS_205.17.packed)
  <folder>/bin         HavenPC.exe + DLLs
  <folder>/saves       settings and saves (made by the game; never touched here)
  <folder>/workspace   temporary work, emptied after a good build

--json prints one JSON object per line for the launcher: {"stage","pct","msg"} / {"error"} / {"done"}.
A stopped install carries on where it was when started again.
"""
import argparse, ctypes, hashlib, json, os, re, runpy, shutil, struct, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
KIT = HERE.parent
TC = KIT / "toolchain/bin"
SERIAL = "SLUS_205.17"
EXE = "HavenPC.exe"
UNITY = 32
CODE_FILES = (SERIAL, "DLL.DAT", "SYS250/NUSOUND2.IRX")   # must match exactly: the game's program code
JSON = False


class Stop(Exception):
    """A problem to show to the player as it is."""


def emit(stage, pct, msg):
    if JSON:
        print(json.dumps({"stage": stage, "pct": round(pct, 1), "msg": msg}), flush=True)
    else:
        print("[%d/4] %5.1f%%  %s" % (stage, pct, msg), flush=True)


# ---- disc image ------------------------------------------------------------------------------------------------------

class Iso:
    """ISO9660 reader (2048-byte sectors; raw 2352-byte images are read too)."""

    def __init__(self, path):
        self.f = open(path, "rb")
        self.size = os.path.getsize(path)
        for self.sector, self.skip in ((2048, 0), (2352, 24), (2352, 16)):
            if self.read(16, 6) == b"\x01CD001":
                break
        else:
            raise Stop("This is not a PS2 disc image (.iso). Pick the .iso file of your Haven disc.")
        pvd = self.read(16, 2048)
        self.files = {}   # path -> (sector, size)
        self.walk(*struct.unpack_from("<I4xI", pvd, 156 + 2), "", set())

    def read(self, lba, size):
        if self.sector == 2048:
            self.f.seek(lba * 2048)
            return self.f.read(size)
        out = bytearray()
        for i in range((size + 2047) // 2048):
            self.f.seek((lba + i) * self.sector + self.skip)
            out += self.f.read(2048)
        return bytes(out[:size])

    def walk(self, lba, size, prefix, seen):
        if lba in seen or size > 16 << 20 or len(seen) > 4096:
            raise Stop("The disc image is damaged (its folder list does not make sense).")
        seen.add(lba)
        d = self.read(lba, size)
        o = 0
        while o < len(d):
            n = d[o]
            if n == 0:   # rest of the sector is empty
                o = (o // 2048 + 1) * 2048
                continue
            if n < 34 or o + n > len(d):
                raise Stop("The disc image is damaged (its folder list does not make sense).")
            ext, length = struct.unpack_from("<I4xI", d, o + 2)
            flags, name = d[o + 25], d[o + 33:o + 33 + d[o + 32]]
            o += n
            if name in (b"\0", b"\1"):
                continue
            name = name.decode("ascii", "replace").split(";")[0].rstrip(".")
            if not re.fullmatch(r"[A-Za-z0-9_\-. ]+", name) or name in (".", ".."):
                raise Stop("The disc image holds a file name that is not allowed: %r" % name)
            if flags & 2:
                self.walk(ext, length, prefix + name + "/", seen)
            else:
                self.files[prefix + name] = (ext, length)

    def chunks(self, path, step=4 << 20):
        lba, size = self.files[path]
        done = 0
        while done < size:
            b = self.read(lba + done // 2048, min(step, size - done))
            if not b:
                raise Stop("The disc image is cut short: %s is not complete. Copy the disc again." % path)
            yield b
            done += len(b)


def known_files():
    return json.loads((HERE / "disc_files.json").read_text(encoding="utf-8"))


def open_disc(path):
    if not os.path.isfile(path):
        raise Stop("File not found: %s" % path)
    iso = Iso(path)
    if "SYSTEM.CNF" not in iso.files:
        raise Stop("This is not a PlayStation 2 game disc.")
    cnf = b"".join(iso.chunks("SYSTEM.CNF")).decode("ascii", "replace")
    m = re.search(r"BOOT2\s*=\s*cdrom0:\\?([^;\s]+)", cnf, re.I)
    boot = m.group(1) if m else "?"
    if boot.upper() != SERIAL:
        raise Stop("This disc is %s. The US version of Haven: Call of the King (%s) is needed." % (boot, SERIAL))
    known = known_files()
    for f in CODE_FILES:
        if f not in iso.files:
            raise Stop("%s is missing from the disc image." % f)
        h = hashlib.sha1()
        for b in iso.chunks(f):
            h.update(b)
        if h.hexdigest() != known[f][1]:
            raise Stop("%s on this disc is different from the known US version. The image may be damaged or modified." % f)
    missing = [f for f in known if f not in iso.files]
    if missing:
        raise Stop("%d files are missing from the disc image (first: %s)." % (len(missing), missing[0]))
    return iso


# ---- stage 1: unpack the disc ----------------------------------------------------------------------------------------

def extract(iso, data, state):
    known = known_files()
    total = sum(s for _, s in iso.files.values()) or 1
    done, bad, last = 0, [], 0.0
    for path, (lba, size) in sorted(iso.files.items(), key=lambda kv: kv[1][0]):
        dst = data / (path + ".packed" if path == SERIAL else path)
        if dst.is_file() and dst.stat().st_size == size and path in state["extracted"]:
            done += size
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        h = hashlib.sha1()
        tmp = dst.with_name(dst.name + ".part")
        with open(tmp, "wb") as out:
            for b in iso.chunks(path):
                out.write(b); h.update(b)
                done += len(b)
                if time.time() - last > 0.25:
                    last = time.time()
                    emit(1, 100.0 * done / total, "Copying the game files from the disc")
        os.replace(tmp, dst)
        if path in known and h.hexdigest() != known[path][1]:
            bad.append(path)
        else:
            state["extracted"].append(path)
    if bad:
        raise Stop("%d game file(s) are damaged in this disc image (first: %s). Copy the disc again." % (len(bad), bad[0]))
    emit(1, 100, "Game files copied")


# ---- stage 2: game code -> C++ ---------------------------------------------------------------------------------------

def clean_env():
    env = {k: v for k, v in os.environ.items()
           if k.upper() not in ("PATH", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH", "GCC_EXEC_PREFIX",
                                "COMPILER_PATH", "PYTHONHOME", "PYTHONPATH", "CXXFLAGS", "LDFLAGS", "NINJA_STATUS")}
    env["PATH"] = str(TC) + os.pathsep + os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")
    return env


def run(cmd, cwd, log, env=None):
    with open(log, "ab") as f:
        f.write(("\n> " + " ".join(map(str, cmd)) + "\n").encode("utf-8", "replace")); f.flush()
        r = subprocess.run(list(map(str, cmd)), cwd=cwd, stdout=f, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                           env=env or clean_env(), creationflags=LOW | NOWIN)
    if r.returncode:
        raise Stop("A build step failed (%s, code %d). Details: %s" % (Path(str(cmd[0])).name, r.returncode, log))


LOW, NOWIN = 0x00004000, 0x08000000   # below-normal priority, no console window


def generate(data, ws, log):
    py = TC / "python.exe"
    elf = ws / "work/unpacked/game.elf"
    for d in ("work/unpacked", "work/dll", "gen"):
        (ws / d).mkdir(parents=True, exist_ok=True)
    emit(2, 2, "Unpacking the game program")
    run([py, HERE / "unrnc.py", "haven", data / (SERIAL + ".packed"), elf.parent], ws, log)
    if not elf.is_file():
        raise Stop("The game program could not be unpacked. Details: %s" % log)
    emit(2, 10, "Placing the level modules")
    run([py, HERE / "dll_link.py", elf, data / "DLL.DAT", ws / "work/unpacked/haven_full.elf", ws / "gen/haven_dll_table.h"], ws, log)
    emit(2, 20, "Converting the sound driver")
    run([py, HERE / "irx_recomp.py", data / "SYS250/NUSOUND2.IRX", "1a0000", ws / "gen/haven_nusound2_rec.inl", "nus2"], ws, log)
    emit(2, 30, "Converting the terrain renderer")
    run([py, HERE / "terrain_gen.py", ws / "gen/haven_vu1_terrain_gen.inl"], ws, log, dict(clean_env(), HAVEN_GAME_ELF=str(elf)))
    emit(2, 40, "Converting the game code to C++")
    out = ws / "recomp_output"
    if out.exists():
        shutil.rmtree(out)
    out.mkdir()
    cfg, n = re.subn(r"(?m)^input = .*$", 'input = "work/unpacked/haven_full.elf"', (HERE / "haven_us.toml").read_text(encoding="utf-8"))
    if n != 1:
        raise Stop("haven_us.toml is damaged.")
    (ws / "haven.toml").write_text(cfg, encoding="utf-8")
    run([HERE / "ps2_recomp.exe", "haven.toml"], ws, log)
    if not (out / "register_functions.cpp").is_file():
        raise Stop("The game code could not be converted. Details: %s" % log)
    emit(2, 90, "Applying the game fixes")
    sys.path.insert(0, str(HERE))
    import game_patches
    try:
        done = game_patches.apply(ws)
    except SystemExit as e:
        raise Stop("A game fix did not fit the converted code: %s" % e)
    with open(log, "a", encoding="utf-8") as f:
        f.write("game fixes: %s\n" % done)
    emit(2, 100, "Game code ready (%d files)" % sum(1 for _ in out.glob("*.cpp")))


# ---- stage 3: compile ------------------------------------------------------------------------------------------------

def jobs_for_this_pc():
    class MS(ctypes.Structure):
        _fields_ = [("len", ctypes.c_uint32), ("load", ctypes.c_uint32)] + [(n, ctypes.c_uint64) for n in "abcdefg"]
    m = MS(); m.len = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    free_gb = m.b / 2 ** 30
    return max(1, min((os.cpu_count() or 4) - 2, int(free_gb / 0.9)))


def write_ninja(ws):
    b = ws / "build"
    (b / "unity").mkdir(parents=True, exist_ok=True)
    k = os.path.relpath(KIT, b).replace("\\", "/")
    rt = k + "/runtime"
    put = lambda p, s: None if p.is_file() and p.read_text(encoding="utf-8") == s else p.write_text(s, encoding="utf-8", newline="\n")
    inc = ["../gen", "../recomp_output", rt + "/ps2xRuntime/include", rt + "/ps2xRuntime/src/lib/Kernel", rt + "/deps/raylib-src/src",
           rt + "/deps/raylib-src/src/external/glfw/include", rt + "/ps2xIOP/include", rt + "/deps/rlimgui-src", rt + "/deps/imgui-src"]
    put(b / "pch.hxx", "#pragma GCC system_header\n" + "".join('#include "%s"\n' % h for h in (
        "ps2_runtime_macros.h", "ps2_runtime.h", "ps2_recompiled_functions.h", "ps2_recompiled_stubs.h", "ps2_syscalls.h", "ps2_stubs.h")))
    put(b / "pch.cxx", "/* empty */\n")
    q = lambda p: p.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")
    common = ("-DGRAPHICS_API_OPENGL_33 -DPLATFORM_DESKTOP -DPS2X_ENABLE_IOP_RPC_TRACE=1 -DPS2_RUNTIME_LOGS=1 -msse4.1 -O3 -DNDEBUG "
              "-std=gnu++20 " + " ".join('-I"%s"' % i for i in inc) + ' -isystem "%s/ffmpeg/include"' % rt)
    n = ["ninja_required_version = 1.5", "cxx = \"%s/toolchain/bin/g++.exe\" \"--sysroot=%s/toolchain\"" % (k, k), "common = " + common,
         "rule cc", "  command = $cxx $common $extra -MMD -MF $out.d -o $out -c $in", "  depfile = $out.d", "  deps = gcc",
         "rule link", "  command = $cxx -msse4.1 -O3 -DNDEBUG -static-libgcc -static-libstdc++ -o $out @$out.rsp",
         "  rspfile = $out.rsp", "  rspfile_content = $in_newline $libs", ""]
    n += ["build pch.hxx.gch: cc pch.cxx | pch.hxx", "  extra = -DPS2X_ENABLE_DEBUG_UI=1 -x c++-header -include pch.hxx", ""]
    objs = []
    src = sorted(p.name for p in (ws / "recomp_output").glob("*.cpp") if p.name != "register_functions.cpp")
    for i in range(0, len(src), UNITY):
        name = "unity/u%03d" % (i // UNITY)
        put(b / (name + ".cxx"), "".join('#include "../../recomp_output/%s"\n' % s for s in src[i:i + UNITY]))
        n += ["build %s.obj: cc %s.cxx | pch.hxx.gch" % (name, name), "  extra = -DPS2X_ENABLE_DEBUG_UI=1 -include pch.hxx"]
        objs.append(name + ".obj")
    n += ["build register.obj: cc ../recomp_output/register_functions.cpp", "  extra = -DPS2X_ENABLE_DEBUG_UI=1 -O0 -g0"]
    objs.append("register.obj")
    for name, f, extra in (("main", "main.cpp", "-DPS2X_ENABLE_DEBUG_UI=1"), ("panel", "lib/ps2_debug_panel.cpp", "-DPS2X_ENABLE_DEBUG_UI=1"),
                           ("audio", "lib/ps2_audio_stream.cpp", "-DPS2X_HAS_FFMPEG=1"), ("vu1", "lib/vu/ps2_vu1_core.cpp", "-DPS2X_HAS_FFMPEG=1")):
        runner = name in ("main", "panel")   # these see the game's functions, like the game code itself
        n += ["build %s.obj: cc %s%s" % (name, q(rt + "/ps2xRuntime/src/" + f), " | pch.hxx.gch" if runner else ""),
              "  extra = " + extra + (" -include pch.hxx" if runner else "")]
        objs.append(name + ".obj")
    L = lambda *a: " ".join('"%s/lib/%s"' % (rt, x) for x in a)
    libs = " ".join([L("libps2_runtime.a", "librlImGui.a", "libimgui.a", "avcodec.lib", "avformat.lib", "avutil.lib", "swresample.lib", "swscale.lib"),
                     "-lbcrypt -lsecur32 -lws2_32 -ladvapi32 -lole32 -lshell32", L("libps2_iop.a", "libraylib.a"),
                     "-lopengl32 -lglu32 -lwinmm -lkernel32 -luser32 -lgdi32 -lwinspool -lshell32 -lole32 -loleaut32 -luuid -lcomdlg32 -ladvapi32"])
    n += ["", "build %s: link %s" % (EXE, " ".join(objs)), "  libs = " + libs, "default " + EXE, ""]
    put(b / "build.ninja", "\n".join(n))
    return b


def compile_game(ws, log, jobs):
    b = write_ninja(ws)
    emit(3, 0, "Building the game (%d at a time)" % jobs)
    env = dict(clean_env(), NINJA_STATUS="[%f/%t] ")
    p = subprocess.Popen([str(TC / "ninja.exe"), "-j", str(jobs)], cwd=b, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, env=env, creationflags=LOW | NOWIN)
    t0, out_of_memory = time.time(), False
    with open(log, "ab") as f:
        for line in p.stdout:
            f.write(line)
            out_of_memory |= b"out of memory" in line or b"cc1plus.exe: error" in line or b"virtual memory" in line
            m = re.match(rb"\[(\d+)/(\d+)\]", line)
            if m:
                d, t = int(m[1]), int(m[2])
                el = time.time() - t0
                left = "" if d < 12 or d == t else ", about %d min left" % max(1, round(el / d * (t - d) / 60))
                emit(3, 100.0 * d / t, "Building the game: part %d of %d%s" % (d, t, left))
    if p.wait():
        if out_of_memory and jobs > 1:
            emit(3, 0, "Not enough memory, trying again with fewer parts at a time")
            return compile_game(ws, log, max(1, jobs // 2))
        raise Stop("The game could not be built. Details: %s" % log)


# ---- stage 4: put in place -------------------------------------------------------------------------------------------

def finish(dest, data, ws, keep):
    emit(4, 10, "Putting the game in place")
    exe = ws / "build" / EXE
    head = exe.read_bytes()[:2] if exe.is_file() else b""
    if head != b"MZ" or exe.stat().st_size < 20 << 20:
        raise Stop("The built game file is not complete.")
    bindir = dest / "bin"
    bindir.mkdir(exist_ok=True)
    for d in (KIT / "runtime/dll").glob("*.dll"):
        shutil.copy2(d, bindir / d.name)
    try:
        shutil.copy2(exe, bindir / (EXE + ".new"))
        os.replace(bindir / (EXE + ".new"), bindir / EXE)
    except PermissionError:
        raise Stop("The game is running. Close it and press the button again.")
    # The game starts the unpacked program; the packed original stays next to it.
    shutil.copy2(ws / "work/unpacked/game.elf", data / SERIAL)
    emit(4, 70, "Cleaning up")
    if not keep:
        for d in ("build", "recomp_output", "gen", "work"):
            shutil.rmtree(ws / d, ignore_errors=True)
    kit = json.loads((KIT / "kit.json").read_text())
    with open(bindir / EXE, "rb") as f:
        sha = hashlib.file_digest(f, "sha256").hexdigest()
    cfg = dest / "launcher_config.json"
    old = json.loads(cfg.read_text(encoding="utf-8")) if cfg.is_file() else {}
    old.update(installed=True, game=SERIAL, kit=kit["id"], exe_sha256=sha, built=time.strftime("%Y-%m-%d %H:%M"))
    tmp = cfg.with_suffix(".tmp")
    tmp.write_text(json.dumps(old, indent=2), encoding="utf-8")
    os.replace(tmp, cfg)
    emit(4, 100, "Ready to play")


def install(args):
    dest = Path(args.to).resolve()
    if not str(dest).isascii() or not str(KIT).isascii():
        raise Stop("The folder name must use plain English letters only: %s" % dest)
    if len(str(dest)) > 120:
        raise Stop("The folder name is too long. Pick a shorter one, like C:\\Games\\Haven.")
    ws, data = dest / "workspace", dest / "game_data"
    try:
        for d in (dest, ws, data):
            d.mkdir(parents=True, exist_ok=True)
    except OSError as e:
        raise Stop("Cannot write to %s (%s). Pick another folder." % (dest, e.strerror))
    log = ws / "setup.log"
    log.write_text("Haven setup %s\n" % time.strftime("%Y-%m-%d %H:%M:%S"), encoding="utf-8")
    kit = json.loads((KIT / "kit.json").read_text())["id"]
    sf = ws / "state.json"
    state = {"extracted": [], "generated": ""}
    if sf.is_file():
        try:
            state.update(json.loads(sf.read_text()))
        except ValueError:
            pass
    save = lambda: sf.write_text(json.dumps(state))
    t0 = time.time()
    try:
        if args.cmd == "install":
            emit(1, 0, "Checking the disc")
            iso = open_disc(args.iso)
            need = sum(s for p, (_, s) in iso.files.items() if p not in state["extracted"]) + (3 << 30)
            free = shutil.disk_usage(dest).free
            if free < need:
                raise Stop("Not enough disk space: %.1f GB needed, %.1f GB free." % (need / 1e9, free / 1e9))
            extract(iso, data, state)
            save()
        elif not (data / (SERIAL + ".packed")).is_file():
            raise Stop("The game files are not there yet. Install from your disc image first.")
        if args.rebuild or state["generated"] != kit or not (ws / "recomp_output/register_functions.cpp").is_file():
            state["generated"] = ""; save()
            if (ws / "build").exists():
                shutil.rmtree(ws / "build")
            generate(data, ws, log)
            state["generated"] = kit
            save()
        compile_game(ws, log, args.jobs or jobs_for_this_pc())
        finish(dest, data, ws, args.keep_work)
    finally:
        save()
    if JSON:
        print(json.dumps({"done": True, "seconds": round(time.time() - t0)}), flush=True)
    else:
        print("Done in %.1f minutes: %s" % ((time.time() - t0) / 60, dest / "bin" / EXE))


def main():
    global JSON
    ap = argparse.ArgumentParser(description="Haven PC installer")
    ap.add_argument("cmd", choices=("check", "install", "rebuild"))
    ap.add_argument("iso", nargs="?")
    ap.add_argument("--to"); ap.add_argument("--jobs", type=int, default=0)
    ap.add_argument("--rebuild", action="store_true"); ap.add_argument("--keep-work", action="store_true")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    JSON = a.json
    try:
        if a.cmd in ("check", "install") and not a.iso or a.cmd != "check" and not a.to:
            ap.error("disc image or --to missing")
        if a.cmd == "check":
            iso = open_disc(a.iso)
            emit(1, 100, "Haven: Call of the King (US), %d files" % len(iso.files))
        else:
            a.rebuild |= a.cmd == "rebuild"
            install(a)
    except Stop as e:
        print(json.dumps({"error": str(e)}) if JSON else "ERROR: %s" % e, flush=True)
        return 1
    except OSError as e:
        msg = "Windows reported a problem: %s" % e
        print(json.dumps({"error": msg}) if JSON else "ERROR: " + msg, flush=True)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
