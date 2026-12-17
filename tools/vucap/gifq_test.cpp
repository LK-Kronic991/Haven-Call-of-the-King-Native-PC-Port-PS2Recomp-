// Plays a PCSX2 .gs dump through GifArbiter -> GS frontend -> CPU backend; prints a hash of VRAM per frame.
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>
std::atomic<int> g_havenVu1Capture{0};
void havenGifSync();
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> d(n); fread(d.data(), 1, n, f); fclose(f);
    uint32_t hs; memcpy(&hs, &d[4], 4); uint32_t hdr[9]; memcpy(hdr, &d[8], 36);
    const size_t st = 8 + hs, ssz = hdr[1]; size_t p = st + ssz + 8192;
    static std::vector<uint8_t> vram(4 << 20);
    auto own = std::make_unique<GSCpuBackend>(); GSCpuBackend *cpu = own.get(); cpu->SetAsync(true);
    GS gs; gs.setRasterBackend(std::move(own)); gs.init(vram.data(), (uint32_t)vram.size(), nullptr);
    memcpy(vram.data(), &d[st + 0x1a9], 4 << 20);
    GifArbiter arb([&](const uint8_t *data, uint32_t size) { gs.processGIFPacket(data, size); });
    int frame = 0; const auto t0 = std::chrono::steady_clock::now();
    while (p < (size_t)n && frame < 3)
    {
        uint8_t id = d[p++];
        if (id == 0) { uint8_t path = d[p++]; uint32_t sz; memcpy(&sz, &d[p], 4); p += 4; arb.submit(GifPathId(path == 0 ? 1 : path), &d[p], sz); arb.drain(); p += sz; }
        else if (id == 1) { p += 1; ++frame; havenGifSync(); std::vector<uint8_t> snap; gs.ReadVram(0, 0, 1, 0, 0); cpu->SnapshotVram(snap);
            uint64_t h = 1469598103934665603ull; for (uint8_t b : snap) h = (h ^ b) * 1099511628211ull; printf("frame %d vram hash %016llx\n", frame, (unsigned long long)h); }
        else if (id == 2) p += 4; else if (id == 3) p += 8192; else break;
    }
    printf("%.2f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}
