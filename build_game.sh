#!/usr/bin/env bash
# Step 3: compile the recompiled C++ (recomp_output/) together with ps2xRuntime
# into a Windows executable. Uses the MSYS2 UCRT64 toolchain installed by build_ps2recomp.
set -euo pipefail

ROOT="$(pwd)"
SRC="$ROOT/tools/PS2Recomp"
RT="$SRC/ps2xRuntime"
BUILD="$SRC/build-game"
OUTDIR="$ROOT/game"

[ -f recomp_output/register_functions.cpp ] || { echo "recomp_output is empty - run recompile.bat first"; exit 1; }

echo "== Installing generated code into ps2xRuntime =="
# PS2Recomp's documented layout: generated .cpp -> src/runner, generated .h -> include.
# Only copy files whose contents changed, so ninja rebuilds just those (one fast Python pass).
python tools/sync_generated.py recomp_output "$RT/src/runner" "$RT/include"
echo "  $(ls "$RT/src/runner" | wc -l) source files in src/runner"

# register_functions.cpp is a single function with ~150k registration calls; GCC's
# optimizer goes superlinear on it (hours). It runs once at startup, so build it at -O0,
# outside the unity batches and without the PCH. Appended once to the runtime's CMakeLists.
MARK="# haven-local: register_functions -O0"
if ! grep -qF "$MARK" "$RT/CMakeLists.txt"; then
    cat >> "$RT/CMakeLists.txt" <<'CMAKE'

# haven-local: register_functions -O0
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/runner/register_functions.cpp" PROPERTIES
    SKIP_UNITY_BUILD_INCLUSION TRUE
    SKIP_PRECOMPILE_HEADERS TRUE
    COMPILE_OPTIONS "-O0;-g0")
CMAKE
    echo "  patched ps2xRuntime/CMakeLists.txt (register_functions.cpp at -O0)"
fi
# MinGW: ffmpeg's prebuilt DLLs already link user32.dll; listing user32 in ffmpeg INTERFACE puts
# libuser32.a before libraylib.a and collides with raylib's CloseWindow / ShowCursor.
python -c '
from pathlib import Path
p = Path("tools/PS2Recomp/ps2xRuntime/CMakeLists.txt")
s = p.read_text(encoding="utf-8")
old = "        ws2_32\n        user32\n        advapi32"
new = "        ws2_32\n        advapi32"
if old in s:
    p.write_text(s.replace(old, new, 1), encoding="utf-8")
    print("  patched ps2xRuntime/CMakeLists.txt (removed user32 before raylib in ffmpeg INTERFACE)")
'

if [ -f vu1_capture_1.bin ]; then
    python tools/vucap/terrain_gen.py
fi
python tools/apply_runtime_patches.py "$RT"

echo "== Configuring (runtime only) =="
# LTO off: upstream notes LTO over thousands of generated functions needs many GB per link.
# Aggressive logs off: very verbose per-call logging would make the game crawl.
cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="-msse4.1" \
    -DCMAKE_CXX_FLAGS="-msse4.1" \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc -static-libstdc++" \
    -DPS2X_BUILD_RECOMP=OFF \
    -DPS2X_BUILD_ANALYZER=OFF \
    -DPS2X_BUILD_TEST=OFF \
    -DPS2X_BUILD_STUDIO=OFF \
    -DPS2X_ENABLE_FFMPEG=ON \
    -DPS2X_ENABLE_LTO=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF

echo "== Building ps2EntryRunner (big - this can take a long time) =="
# Lower PS2X_JOBS (e.g. PS2X_JOBS=4) if the PC runs out of memory.
JOBS="${PS2X_JOBS:-$(nproc)}"
echo "  using $JOBS parallel jobs"
time cmake --build "$BUILD" --target ps2EntryRunner --parallel "$JOBS" -- -k 0

echo "== Staging executable =="
mkdir -p "$OUTDIR"
EXE="$(find "$BUILD" -name 'ps2EntryRunner.exe' | head -1 || true)"
[ -n "$EXE" ] || { echo "ps2EntryRunner.exe not produced"; exit 1; }
cp "$EXE" "$OUTDIR/Haven.exe"

# Copy all FFmpeg runtime DLLs (and their transitive deps) staged in ThirdParty/ffmpeg-prefix/bin
for ffdir in "$BUILD/ThirdParty/ffmpeg-prefix/src/ffmpeg_external/bin" "$(dirname "$EXE")"; do
    if [ -d "$ffdir" ]; then
        for ffdll in "$ffdir"/*.dll; do
            [ -e "$ffdll" ] || continue
            cp -u "$ffdll" "$OUTDIR/"
        done
    fi
done

# Copy the MSYS2 runtime DLLs the exe depends on (e.g. libwinpthread-1.dll) next to it,
# so it runs from Explorer without C:\msys64\ucrt64\bin on PATH. Repeat until no new ones
# appear, since a copied DLL can pull in further DLLs.
echo "== Copying required MSYS2 DLLs =="
for pass in 1 2 3; do
    new=0
    for bin in "$OUTDIR"/*.exe "$OUTDIR"/*.dll; do
        [ -e "$bin" ] || continue
        while read -r dll; do
            [ -n "$dll" ] || continue
            if [ ! -e "$OUTDIR/$(basename "$dll")" ]; then
                cp "$dll" "$OUTDIR/"; echo "  + $(basename "$dll")"; new=1
            fi
        done < <(ldd "$bin" 2>/dev/null | awk '$3 ~ /^\/ucrt64\// {print $3}')
    done
    [ "$new" = 1 ] || break
done
ls -l "$OUTDIR"
echo "Done. Executable: game/Haven.exe"

# haven-local: porting progress summary (never fails the build)
python progress.py --log || echo "progress.py failed (build itself is fine)"
