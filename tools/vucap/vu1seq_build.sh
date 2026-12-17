#!/bin/bash
# How tools/haven_vu1_seq.inl was made (sandbox, 2026-12-01). Needs the patched runtime sources + objects as in
# vu1aot_build.sh. Steps:
#  1. Find renderers whose output does not depend on pipeline timing: build a copy of the VU1 core with every
#     latency set to 1 (kFmacLatency, usage.latency/viLatency/vfLatency, queueQ/queueP readyCycle = cycle+1,
#     EFU resource free at once, XGKICK copies the whole packet at once) and compare
#     RESETRUN=1 OUTDIGEST=1 runs against the normal engine on vu1_capture_N.bin. Renderer ids (pair at 0x1900)
#     with zero GIF/register/memory differences can run sequentially.
#  2. Generator build (-DHAVEN_AOT_GENERATOR) of ps2_vu1_core.cpp + vu1aot_bench.cpp, then
#       BENCH=1 SEQGEN=haven_vu1_seq.inl SEQIMAGES=<id,id,...> ./vu1gen vu1_capture_N.bin ...
#  3. Check: build with the new .inl, OUTDIGEST=1 with PS2X_VU1_SEQ=0 vs default on every capture must match
#     (with and without RESETRUN=1).
# Ids used (capture 3 + checked on capture 4):
#   01fff93c81e703bc (skinned/lit renderer a3659..), 01c6c1bf8000033c, 000002ff10031801, 01c8c8be8000033c,
#   01e609c88000033c, 000002ff03e1f002
# Not sequential-safe: 01e021bf81e703bc (main renderer e188), 800002ff3f800000 (planet) - they rely on Q/flag timing.
