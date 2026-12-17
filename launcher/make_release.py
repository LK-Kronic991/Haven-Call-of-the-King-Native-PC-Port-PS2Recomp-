#!/usr/bin/env python3
"""Makes everything for a GitHub release in launcher/out/release/vX.Y.Z. Nothing is uploaded.

  python launcher/make_release.py            needs a normal game build and MSYS2 UCRT64
Change the version in launcher/VERSION and the text in launcher/NOTES.md first.

  HavenPC-vX.Y.Z.zip         the whole download
  haven-patch-vX.Y.Z.zip     the same without the toolchain, for the launcher's own updates
  HavenPC-source-vX.Y.Z.zip  the source code that belongs to it (required by the GPL of PS2Recomp)
  release.json               tells the launcher what to fetch, with SHA-256
"""
import hashlib, json, os, re, shutil, subprocess, sys, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
UCRT = Path(os.environ.get("UCRT64", "C:/msys64/ucrt64"))
VERSION = (HERE / "VERSION").read_text().strip()
OUT = HERE / "out/release" / ("v" + VERSION)
APP = HERE / "out/release/HavenPC"
env = dict(os.environ, PATH=str(UCRT / "bin") + os.pathsep + os.environ["PATH"])
sys.path.insert(0, str(HERE))
import check_release


def run(*cmd):
    subprocess.run([str(c) for c in cmd], check=True, env=env)


def pack(name, files):
    """files: (path on disk, path in the zip), sorted so the same content gives the same zip"""
    z = OUT / name
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as f:
        for src, dst in sorted(files, key=lambda x: x[1]):
            i = zipfile.ZipInfo(dst, (2026, 1, 1, 0, 0, 0))
            i.external_attr = 0o644 << 16
            i.compress_type = zipfile.ZIP_DEFLATED
            f.writestr(i, src if isinstance(src, bytes) else Path(src).read_bytes())
    print("  %-34s %6.1f MB" % (name, z.stat().st_size / 1e6))
    with open(z, "rb") as f:
        return z.stat().st_size, hashlib.file_digest(f, "sha256").hexdigest()


def tree(base, prefix, skip=lambda r: False):
    for p in base.rglob("*"):
        r = p.relative_to(base).as_posix()
        if p.is_file() and not skip(r):
            yield p, prefix + r


def toolchain_sources():
    """Where the source of every bundled MSYS2 package is (GPL section 6d)."""
    out = subprocess.run([str(UCRT.parent / "usr/bin/pacman.exe"), "-Qi"] + ["mingw-w64-ucrt-x86_64-" + p for p in (
        "gcc binutils crt headers winpthreads libwinpthread libgcc libstdc++ windows-default-manifest ninja python gmp mpfr mpc isl "
        "zlib zstd libiconv gettext-runtime expat bzip2 xz libffi openssl mpdecimal").split()], capture_output=True, text=True, env=dict(env, LC_ALL="C")).stdout
    rows = []
    for b in out.split("\n\n"):
        g = dict(re.findall(r"(?m)^(Name|Version|Licenses)\s*: (.*)$", b))
        if len(g) == 3:
            rows.append("%-28s %-16s %s" % (g["Name"].replace("mingw-w64-ucrt-x86_64-", ""), g["Version"], g["Licenses"]))
    if len(rows) < 18:
        sys.exit("make_release: package list incomplete")
    return ("Source code\n===========\n\n"
            "The launcher, installer, runtime and changed PS2Recomp: HavenPC-source-v%s.zip, next to this download on\n"
            "https://github.com/LK-Kronic991/Haven-Call-of-the-King-Native-PC-Port-PS2Recomp-/releases\n\n"
            "kit/toolchain holds these unchanged packages of MSYS2 (UCRT64). Their source code:\n"
            "https://repo.msys2.org/mingw/sources/ (mingw-w64-<name>-<version>.src.tar.zst), build files:\n"
            "https://github.com/msys2/MINGW-packages\n\n" % VERSION + "\n".join(rows) + "\n").encode()


def source_files():
    ps2 = ROOT / "tools/PS2Recomp"
    made = check_release.GAME_MADE
    tracked = subprocess.run(["git", "-C", str(ps2), "ls-files"], capture_output=True, text=True, check=True, env=env).stdout.split("\n")
    seen = set()
    extra = [p.relative_to(ps2).as_posix() for d in ("ps2xRuntime/include", "ps2xRuntime/src", "ps2xIOP") for p in (ps2 / d).rglob("haven_*")]
    for r in tracked + extra:
        p = ps2 / r
        if r and r not in seen and p.is_file() and p.name not in made and "/runner/" not in r:
            seen.add(r)
            yield p, "tools/PS2Recomp/" + r
    for p in (ROOT / "tools").iterdir():
        if p.is_file() and p.suffix in (".py", ".inl", ".h", ".cpp") and p.name not in made:
            yield p, "tools/" + p.name
    yield from tree(ROOT / "tools/gpu", "tools/gpu/", lambda r: "__pycache__" in r)
    yield from ((p, d) for p, d in tree(ROOT / "tools/vucap", "tools/vucap/", lambda r: "__pycache__" in r) if p.suffix in (".py", ".cpp", ".sh"))
    yield from tree(HERE, "launcher/", lambda r: r.startswith("out/") or "__pycache__" in r)
    for f in ("recompile.sh", "build_game.sh", "build_ps2recomp.sh", "work/config/haven.toml", "README.md", "BUILDING.md",
              "LICENSE", ".gitignore", ".github/workflows/release.yml", "docs/launcher.png"):
        yield ROOT / f, f


def main():
    if not re.fullmatch(r"\d+\.\d+\.\d+", VERSION):
        sys.exit("make_release: launcher/VERSION must look like 1.2.3")
    run(sys.executable, HERE / "make_kit.py")
    run(UCRT / "bin/cmake.exe", "-S", HERE, "-B", HERE / "out/build", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release")
    run(UCRT / "bin/cmake.exe", "--build", HERE / "out/build")
    for d in (APP, OUT):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True)
    shutil.copytree(HERE / "out/kit", APP / "kit")
    shutil.copy2(HERE / "out/build/HavenLauncher.exe", APP)
    shutil.copy2(HERE / "README.txt", APP)
    shutil.copy2(ROOT / "LICENSE", APP / "kit/licenses/GPL-3.0.txt")
    (APP / "kit/licenses/SOURCES.txt").write_bytes(toolchain_sources())
    print("Packing")
    info = {"version": VERSION, "toolchain": json.loads((APP / "kit/kit.json").read_text())["toolchain"]}
    for key, name, skip in (("full", "HavenPC-v%s.zip", lambda r: False), ("patch", "haven-patch-v%s.zip", lambda r: r.startswith("kit/toolchain/"))):
        size, sha = pack(name % VERSION, tree(APP, "HavenPC/", skip))
        info.update({key: name % VERSION, key + "_size": size, key + "_sha256": sha})
    pack("HavenPC-source-v%s.zip" % VERSION, ((p, "HavenPC-source/" + d) for p, d in source_files()))
    (OUT / "release.json").write_text(json.dumps(info, indent=2) + "\n")
    shutil.copy2(HERE / "NOTES.md", OUT / "NOTES.md")
    check_release.check(OUT)
    print("Ready to look at (nothing uploaded):", OUT)


main()
