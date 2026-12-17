# How tools/haven_vu1_blk.inl was made (Linux build tree used for the VU1 bench; notes, not run by the build).
# 1. generator build of the VU1 core (HAVEN_AOT_GENERATOR) + tools/vucap/vu1aot_bench.cpp
# 2. MULTI=1 BENCH=1 BLKGEN=haven_vu1_blk.inl BLKIMAGES=all ./vu1gen vu1_capture_3.bin vu1_capture_4.bin
#    (BLKIMAGES = comma-separated renderer ids, i.e. the pair at 0x1900, or "all")
# 3. check: OUTDIGEST=1 [RESETRUN=1] bench with and without PS2X_VU1_BLK=0, and against PS2X_VU1_REFERENCE=1
#    -> identical digests (GIF output, registers, VU memory) for every run.
