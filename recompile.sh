#!/usr/bin/env bash
# Step 2: convert Haven's MIPS code into C++.
#  a) tools/dll_link.py gives every DLL.DAT level module a fixed address (0x02000000+),
#     relocates it there and folds it into work/unpacked/haven_full.elf
#  b) ps2_recomp translates game.elf + all level modules in one go
set -euo pipefail
B="tools/PS2Recomp/build-mingw"
CFG="work/config/haven.toml"
FULL_CFG="work/config/haven_full.toml"

echo "== Linking DLL.DAT level modules =="
mkdir -p work/dll
python tools/dll_link.py work/unpacked/game.elf extracted/DLL.DAT \
    work/unpacked/haven_full.elf work/dll/haven_dll_table.h

# same config, but pointed at the combined ELF (haven.toml itself is left alone)
sed 's#^input = .*#input = "work/unpacked/haven_full.elf"#' "$CFG" > "$FULL_CFG"

rm -rf recomp_output && mkdir -p recomp_output   # start clean each run

echo "== Haven fixes to the recompiler (tools/patch_recompiler.py) =="
python tools/patch_recompiler.py
cmake --build "$B" --target ps2_recomp

echo "== Running ps2_recomp with $FULL_CFG =="
time "$B/ps2xRecomp/ps2_recomp.exe" "$FULL_CFG"

echo
echo "== Output =="
echo "Files:  $(find recomp_output -type f | wc -l)"
echo "Level-module files: $(ls recomp_output | grep -c -E '^(lev|spcbtl|queenbtl|skybtl)_' || true)"
echo "Size:   $(du -sh recomp_output | cut -f1)"
echo "Done."
