#!/usr/bin/env bash
# Builds PS2Recomp with MSYS2 (UCRT64 GCC + CMake + Ninja) - no Visual Studio.
# Launched by build_ps2recomp.bat; output also goes to build_ps2recomp.log.
set -euo pipefail

ROOT="$(pwd)"
SRC="$ROOT/tools/PS2Recomp"
BUILD="$SRC/build-mingw"

echo "== Installing/updating toolchain packages (first run takes a few minutes) =="
# Mirrors sometimes rate-limit (HTTP 429); pacman then aborts. Retry with a pause -
# each retry tends to hit a different mirror, and already-downloaded packages are cached.
PKGS="git diffutils mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-python"
ok=0
for attempt in 1 2 3 4 5; do
    if pacman -Sy --needed --noconfirm --disable-download-timeout $PKGS; then ok=1; break; fi
    echo "Package download failed (attempt $attempt/5) - retrying in $((attempt * 15))s..."
    sleep $((attempt * 15))
done
[ "$ok" = 1 ] || { echo "Could not download packages - check your internet connection and try again later."; exit 1; }

echo "== Toolchain =="
gcc --version | head -1
cmake --version | head -1
echo "ninja $(ninja --version)"

[ -f "$SRC/CMakeLists.txt" ] || { echo "PS2Recomp not found at $SRC - run run_setup.bat first"; exit 1; }
git -C "$SRC" submodule update --init --recursive

echo "== Configuring =="
# FFmpeg off: the Windows path downloads MSVC-only import libs. Only affects FMV playback.
# Studio off: optional GUI, not needed for analyze/recompile.
cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="-msse4.1" \
    -DCMAKE_CXX_FLAGS="-msse4.1" \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc -static-libstdc++" \
    -DPS2X_ENABLE_FFMPEG=OFF \
    -DPS2X_BUILD_STUDIO=OFF \
    -DPS2X_BUILD_TEST=OFF

echo "== Building =="
# -k 0: keep going after errors so every failure shows up in one run
cmake --build "$BUILD" --parallel -- -k 0

# Self-tests disabled: upstream test file misses #include <cstring> (MSVC-only build).

echo
echo "== Built executables =="
find "$BUILD" -maxdepth 2 -name '*.exe' -printf '  %P\n'
echo "Done."
