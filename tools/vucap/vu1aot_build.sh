#!/bin/bash
# regenerate AOT from captures and build + verify bench
set -e
cp /tmp/aot/haven_vu1_fast.inl /tmp/rtt/ps2xRuntime/src/lib/vu/
rm -f /tmp/rtt/ps2xRuntime/src/lib/vu/haven_vu1_aot.inl
cd /tmp/rtt/ps2xRuntime; I="-Iinclude -Iinclude/runtime -Isrc/lib/vu -Isrc/lib/gs"
OBJS="/tmp/vb2/ps2_vu1_lower.o /tmp/vb2/ps2_vu1_upper.o /tmp/vb2/gs_frontend.o /tmp/vb2/ps2_gif_arbiter.o /tmp/vb2/gs_cpu_backend.o /tmp/vb2/ps2_gs_memory.o"
g++ -std=c++20 -O1 -DHAVEN_AOT_GENERATOR -c src/lib/vu/ps2_vu1_core.cpp $I -o /tmp/gen/core.o
g++ -o /tmp/gen/vu1aot /tmp/gen/core.o /tmp/gen/vubench.o $OBJS -lpthread -ldl
cd /tmp/gen; rm -f haven_vu1_aot.inl
for c in "$@"; do :; done
MULTI=1 BENCH=1 AOTGEN=/tmp/gen/haven_vu1_aot.inl ./vu1aot "$@" 2>&1 | grep vu1aot
cp /tmp/gen/haven_vu1_aot.inl /tmp/rtt/ps2xRuntime/src/lib/vu/
cd /tmp/rtt/ps2xRuntime
g++ -std=c++20 -O2 -c src/lib/vu/ps2_vu1_core.cpp $I -o /tmp/gen/core_aot.o
g++ -o /tmp/gen/vubench_aot /tmp/gen/core_aot.o /tmp/gen/vubench2.o $OBJS -lpthread -ldl
cd /tmp/gen
for c in "$@"; do
DIGEST=1 BENCH=1 PS2X_VU1_AOT=0 ./vubench_aot "$c" > d0.txt 2> t0.txt; DIGEST=1 BENCH=1 ./vubench_aot "$c" > d1.txt 2> t1.txt
cmp -s d0.txt d1.txt && echo "IDENTICAL ($(wc -l < d0.txt) runs)" || { echo DIFF; diff d0.txt d1.txt | head -4; }
echo "ref $(head -1 t0.txt) | aot $(head -1 t1.txt)"
done
