// Plays an HGSR recording on the CPU backend until the first draw using texture <tbp>, then dumps that
// texture through its CLUT as a PPM and prints the CLUT.
#include "runtime/gs/gs_cpu_backend.h"
#include "haven_gs_addr.h"
#include <cstdio>
#include <cstring>
#include <vector>
std::atomic<int> g_havenVu1Capture{0};
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb"); uint32_t want = atoi(argv[2]); const char *out = argv[3];
    uint32_t h[8]; fread(h, 4, 8, f);
    std::vector<uint8_t> vram(h[2]); fread(vram.data(), 1, vram.size(), f);
    uint16_t clut[512]; uint32_t cbp[2]; fread(clut, 2, 512, f); fread(cbp, 4, 2, f);
    GSCpuBackend b; b.SetAsync(false); b.Initialize(vram.data(), vram.size()); b.HavenSetClutState(clut, cbp);
    std::vector<uint8_t> pl;
    for (;;)
    {
        uint8_t k; uint32_t sz;
        if (fread(&k, 1, 1, f) != 1 || fread(&sz, 4, 1, f) != 1) break;
        pl.resize(sz); fread(pl.data(), 1, sz, f);
        if (k == 1) {
            GSPrimitiveBatch p; memcpy(&p, pl.data(), sizeof p);
            const auto &t = p.state.context.tex0;
            if (p.state.prim.tme && t.tbp0 == want) {
                b.Flush();
                const uint32_t w = 1u << t.tw, hh = 1u << t.th;
                printf("tex tbp %u tbw %u psm %u %ux%u cbp %u cpsm %u csm %u csa %u\nclut:", t.tbp0, t.tbw, t.psm, w, hh, t.cbp, t.cpsm, t.csm, t.csa);
                uint32_t pal[256];
                const uint32_t n = t.psm == 20 ? 16 : 256;
                for (uint32_t i = 0; i < n; ++i) {
                    uint32_t x, y;
                    if (n == 16) { x = i & 7; y = i >> 3; }
                    else { uint32_t si = (i & ~0x18u) | ((i & 8u) << 1) | ((i & 0x10u) >> 1); x = si & 15; y = si >> 4; }
                    pal[i] = b.ReadVram(t.cpsm, t.cbp, 1, x, y);
                    if (i < 32) printf(" %08x", pal[i]);
                }
                printf("\n");
                FILE *o = fopen(out, "wb"); fprintf(o, "P6 %u %u 255\n", w, hh);
                for (uint32_t y = 0; y < hh; ++y) for (uint32_t x = 0; x < w; ++x) {
                    uint32_t idx = b.ReadVram(t.psm, t.tbp0, t.tbw, x, y); uint32_t c = pal[idx & 255];
                    uint8_t rgb[3] = {(uint8_t)c, (uint8_t)(c >> 8), (uint8_t)(c >> 16)}; fwrite(rgb, 1, 3, o); }
                fclose(o);
                return 0;
            }
            b.Submit(p);
        } else if (k == 2) { GSTex0Reg t; GSTexClutReg c; memcpy(&t, pl.data(), sizeof t); memcpy(&c, pl.data() + sizeof t, sizeof c); b.LoadClut(t, c); }
        else if (k == 3) { GSTransferCommand t; memcpy(&t, pl.data(), sizeof t); b.BeginTransfer(t); }
        else if (k == 4) b.UploadImage(pl.data(), sz);
        else if (k == 5) b.TextureFlush();
        else if (k == 6) { GSContext c; uint32_t rgba; memcpy(&c, pl.data(), sizeof c); memcpy(&rgba, pl.data() + sizeof c, 4); b.ClearFramebuffer(c, rgba); }
        else if (k == 7) { uint32_t a[6]; memcpy(a, pl.data(), 24); b.WriteVram(a[0], a[1], a[2], a[3], a[4], a[5]); }
    }
    printf("not found\n");
}
