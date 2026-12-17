#!/usr/bin/env python3
"""Checks a finished release folder: hashes, no game files, no private details.   python check_release.py <folder>"""
import hashlib, json, re, sys, zipfile
from pathlib import Path

# Made from the game disc: never in any download.
GAME_MADE = {"ps2_recompiled_functions.h", "ps2_recompiled_stubs.h", "haven_dll_table.h", "haven_nusound2_rec.inl",
             "haven_vu1_terrain_gen.inl", "haven_vu1_aot.inl", "haven_vu1_seq.inl", "haven_vu1_blk.inl",
             "register_functions.cpp"}
GAME_EXT = (".iso", ".irx", ".elf", ".pss", ".dat", ".rel", ".vag", ".bnk")
GAME_NAME = re.compile(r"(^|/)(SL[UE]S_\d|BASLUS|SYSTEM\.CNF|HavenPC\.exe|Haven\.exe|vu1_capture|gs_record|game_data/|saves/)|_0x[0-9a-f]{6}\.cpp$", re.I)
PRIVATE = re.compile(rb"C:[\\/]+Users[\\/]+(?!Public|runneradmin)[A-Za-z0-9_. -]+|[A-Za-z0-9._+-]+@(gmail|hotmail|outlook|yahoo)\.[a-z.]+", re.I)


def check(folder):
    folder, bad = Path(folder), []
    info = json.loads((folder / "release.json").read_text())
    disc = {}
    for k in ("full", "patch"):
        f = folder / info[k]
        with open(f, "rb") as h:
            if f.stat().st_size != info[k + "_size"] or hashlib.file_digest(h, "sha256").hexdigest() != info[k + "_sha256"]:
                bad.append("%s does not match release.json" % f.name)
    zips = sorted(folder.glob("*.zip"))
    if len(zips) != 3:
        bad.append("expected 3 zips, found %d" % len(zips))
    with zipfile.ZipFile(folder / info["full"]) as z:
        disc = {v[1]: k for k, v in json.loads(z.read("HavenPC/kit/haven/disc_files.json")).items() if v[0] > 64}
        if json.loads(z.read("HavenPC/kit/kit.json"))["version"] != info["version"]:
            bad.append("kit.json has another version")
    n = 0
    for f in zips:
        with zipfile.ZipFile(f) as z:
            for i in z.infolist():
                n += 1
                name, d = i.filename, z.read(i)
                base = name.rsplit("/", 1)[-1]
                if base in GAME_MADE or GAME_NAME.search(name) or name.lower().endswith(GAME_EXT) and "toolchain" not in name:
                    bad.append("%s: %s looks like a game file" % (f.name, name))
                if hashlib.sha1(d).hexdigest() in disc:
                    bad.append("%s: %s is a file from the disc (%s)" % (f.name, name, disc[hashlib.sha1(d).hexdigest()]))
                if "/toolchain/" not in name:
                    m = PRIVATE.search(d)
                    if m:
                        bad.append("%s: %s holds %r" % (f.name, name, m[0][:60]))
    if bad:
        sys.exit("check_release: NOT OK\n  " + "\n  ".join(bad[:40]))
    print("  checked %d files: hashes right, no game files, no private details" % n)


if __name__ == "__main__":
    check(sys.argv[1])
