// haven-local test (not built by build_game): Haven's LIBSD.IRX + SDRDRV.IRX on the emulated IOP, driven the
// way the EE libsdr does during a PSS movie (sceSdInit, SetParam volumes, BlockTrans loop, BlockTransStatus).
// Build (Linux / MSYS2), from tools/PS2Recomp/ps2xIOP:
//   for f in $(sed -n 8,34p CMakeLists.txt | tr -d ' \r'); do g++ -std=c++20 -O1 -c $f -Iinclude -Isrc -o o/$(basename $f .cpp).o; done
//   ar rcs libiop.a o/*.o
//   sed 's/class Host final/class Host/' tests/iop_compat_test_support.h > tests/iop_compat_test_support2.h
//   g++ -std=c++20 -O1 ../../iop_sdtest.cpp -Iinclude -Isrc libiop.a -o sdtest
//   ./sdtest ../../../extracted/SYS250/LIBSD.IRX ../../../extracted/SYS250/SDRDRV.IRX
// Expected (2 Dec 2026): status position moves ~9.6 KB per 50 ms with the bank bit toggling, peak ~6000.
// Drives the game's LIBSD.IRX + SDRDRV.IRX on the emulated IOP the way the EE libsdr (sceSdRemote)
// does during a PSS movie: SetParam volume, BlockTrans (PCM AutoDMA, loop), BlockTransStatus polling.
#include "tests/iop_compat_test_support2.h"
#include <cmath>
#include <cstdio>
#include <fstream>
using namespace ps2x::iop;
struct H : iop_test::Host
{
    H() : iop_test::Host(0x800000u) {}
    int peak = 0; size_t frames = 0;
    void audioOutput(const int16_t *s, size_t n) override
    {
        frames += n;
        for (size_t i = 0; i < n * 2; ++i) peak = std::max(peak, std::abs(int(s[i])));
    }
    void log(LogLevel, std::string_view m) override { std::fprintf(stderr, "[iop] %.*s\n", int(m.size()), m.data()); }
};
static std::vector<uint8_t> slurp(const char *p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
int main(int argc, char **argv)
{
    H host;
    IopSubsystem iop(host);
    auto load = [&](const char *path, uint32_t at) {
        auto img = slurp(path);
        host.writeGuest(at, img.data(), img.size());
        auto r = iop.loadModuleBuffer(at);
        std::printf("load %s: ok=%d id=%d result=%d\n", path, int(r.handled), r.moduleId, r.startResult);
    };
    load(argv[1], 0x100000u); // LIBSD.IRX
    load(argv[2], 0x200000u); // SDRDRV.IRX
    for (int i = 0; i < 100; ++i) iop.runEeCycles(294912000ull / 600u);
    std::printf("canBind 0x80000701: %d\n", int(iop.canBindRpc(0x80000701u)));
    const uint32_t buf = 0x300000u; // EE-side RPC buffer
    auto call = [&](uint32_t fno, std::initializer_list<uint32_t> args, uint32_t rsize = 0x10u) {
        uint32_t w[16] = {buf};
        int i = 1; for (uint32_t a : args) w[i++] = a;
        host.writeGuest(buf, w, sizeof(w));
        RpcRequest rq{};
        rq.sid = 0x80000701u; rq.function = fno; rq.mode = 0u;
        rq.send = {buf, 0x40u}; rq.receive = {buf, rsize};
        RpcResult r = iop.handleRpc(rq);
        uint32_t ret = 0; host.readGuest(buf, &ret, 4);
        return std::make_pair(r.handled, ret);
    };
    // PCM: 0x4000 bytes, SPU2 block format: 512 bytes L then 512 bytes R (256 samples each)
    const uint32_t size = 0x4000u;
    const uint32_t iopBuf = iop.allocateMemory(size, 64u);
    std::vector<int16_t> pcm(size / 2);
    for (uint32_t blk = 0; blk < size / 1024u; ++blk)
        for (uint32_t i = 0; i < 256; ++i)
        {
            const double t = (blk * 256 + i) / 48000.0;
            const int16_t v = int16_t(12000 * std::sin(2 * M_PI * 440 * t));
            pcm[blk * 512 + i] = v; pcm[blk * 512 + 256 + i] = v;
        }
    (void)iop.writeMemory(iopBuf, pcm.data(), size);
    std::printf("iop buffer 0x%x\n", iopBuf);
    { auto in = call(0x8000u, {0u}); std::printf("sceSdInit handled=%d ret=%d\n", int(in.first), int(in.second)); }
    for (int i = 0; i < 20; ++i) iop.runEeCycles(294912000ull / 600u);
    call(0x8010u, {0x0980u, 0x3FFFu}); call(0x8010u, {0x0A80u, 0x3FFFu}); call(0x8010u, {0x0981u, 0x3FFFu}); call(0x8010u, {0x0A81u, 0x3FFFu});
    auto v1 = call(0x8010u, {0x0F80u, 0x3FFFu}); // changeInputVolume: core0 AVOL L
    auto v2 = call(0x8010u, {0x1080u, 0x3FFFu}); //                    core0 AVOL R
    std::printf("SetParam handled %d %d\n", int(v1.first), int(v2.first));
    auto bt = call(0x80E0u, {0u, 0x13u, iopBuf, size, iopBuf}); // BlockTrans core 0, loop
    std::printf("BlockTrans handled=%d ret=%d\n", int(bt.first), int(bt.second));
    size_t f0 = host.frames;
    uint32_t lastPos = 0;
    for (int ms = 0; ms < 500; ms += 50)
    {
        for (int k = 0; k < 50; ++k) iop.runEeCycles(294912000ull / 1000u);
        auto st = call(0x8100u, {0u});
        std::printf("t=%3d ms status=0x%08x (pos %u) frames=%zu peak=%d\n", ms + 50, st.second, (st.second & 0xFFFFFFu) - iopBuf, host.frames - f0, host.peak);
        lastPos = st.second;
    }
    (void)lastPos;
    return 0;
}
