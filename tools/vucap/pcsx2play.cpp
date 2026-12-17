// Plays a PCSX2 .gs dump (decompressed) through our GS frontend + CPU backend.
// Writes frame PPMs and an HGSR recording (same format as our F9 recorder).
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "haven_gs_addr.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
std::atomic<int> g_havenVu1Capture{0};

static FILE *g_rec = nullptr;
static void rec(uint8_t kind, const void *a, uint32_t na, const void *b = nullptr, uint32_t nb = 0)
{
    if (!g_rec) return;
    uint32_t t = na + nb; fwrite(&kind, 1, 1, g_rec); fwrite(&t, 4, 1, g_rec);
    if (na) fwrite(a, 1, na, g_rec); if (nb) fwrite(b, 1, nb, g_rec);
}
struct Tee : GSRasterBackend {
    GSCpuBackend *c;
    explicit Tee(GSCpuBackend *b) : c(b) {}
    void Initialize(uint8_t *v, uint32_t s) override { c->Initialize(v, s); }
    void Reset() override { c->Reset(); }
    void Submit(const GSPrimitiveBatch &b) override { rec(1, &b, sizeof b); c->Submit(b); }
    void LoadClut(const GSTex0Reg &t, const GSTexClutReg &x) override { rec(2, &t, sizeof t, &x, sizeof x); c->LoadClut(t, x); }
    void BeginTransfer(const GSTransferCommand &t) override { rec(3, &t, sizeof t); c->BeginTransfer(t); }
    void UploadImage(const uint8_t *d, uint32_t n) override { rec(4, d, n); c->UploadImage(d, n); }
    void Flush() override { c->Flush(); }
    void TextureFlush() override { rec(5, nullptr, 0); c->TextureFlush(); }
    void Sync(GSSyncReason r) override { c->Sync(r); }
    PresentationFrame Present(const GSPresentationRequest &r) override { return c->Present(r); }
    bool ClearFramebuffer(const GSContext &x, uint32_t rgba) override { rec(6, &x, sizeof x, &rgba, 4); return c->ClearFramebuffer(x, rgba); }
    uint32_t ConsumeLocalToHostBytes(uint8_t *d, uint32_t m) override { return c->ConsumeLocalToHostBytes(d, m); }
    uint32_t ReadVram(uint32_t a, uint32_t b, uint32_t w, uint32_t x, uint32_t y) const override { return c->ReadVram(a, b, w, x, y); }
    void WriteVram(uint32_t a, uint32_t b, uint32_t w, uint32_t x, uint32_t y, uint32_t v) override { uint32_t r[6] = {a, b, w, x, y, v}; rec(7, r, 24); c->WriteVram(a, b, w, x, y, v); }
    void SnapshotVram(std::vector<uint8_t> &o) const override { c->SnapshotVram(o); }
    GSTransferSnapshot GetTransferSnapshot() const override { return c->GetTransferSnapshot(); }
};

int main(int argc, char **argv)
{
    if (argc < 3) { printf("pcsx2play <dump.gs> <outdir> [vramOffset] [maxFrames]\n"); return 1; }
    FILE *f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> d(n); fread(d.data(), 1, n, f); fclose(f);
    uint32_t hs; memcpy(&hs, &d[4], 4);
    uint32_t hdr[9]; memcpy(hdr, &d[8], 36);
    const size_t st = 8 + hs, ssz = hdr[1];
    const uint32_t vofs = argc > 3 ? strtoul(argv[3], nullptr, 0) : 0x1a9;
    const int maxFrames = argc > 4 ? atoi(argv[4]) : 1000;
    std::vector<uint8_t> regs(d.begin() + st + ssz, d.begin() + st + ssz + 8192);
    size_t p = st + ssz + 8192;

    static std::vector<uint8_t> vram(4 << 20);
    auto own = std::make_unique<GSCpuBackend>(); GSCpuBackend *cpu = own.get(); cpu->SetAsync(false);
    GS gs; gs.setRasterBackend(std::make_unique<Tee>(cpu));
    gs.init(vram.data(), (uint32_t)vram.size(), nullptr);
    cpu->Flush();
    memcpy(vram.data(), &d[st + vofs], 4 << 20);
    std::string out = argv[2];
    g_rec = fopen((out + "/pcsx2_record.bin").c_str(), "wb");
    {
        const uint32_t header[8] = {0x52534748u, 1u, (uint32_t)vram.size(), (uint32_t)sizeof(GSPrimitiveBatch), (uint32_t)sizeof(GSTransferCommand),
                                    (uint32_t)sizeof(GSContext), (uint32_t)sizeof(GSPresentationRequest), (uint32_t)sizeof(GSTex0Reg)};
        fwrite(header, 4, 8, g_rec); fwrite(vram.data(), 1, vram.size(), g_rec);
        uint16_t clut[512] = {}; uint32_t cbp[2] = {}; fwrite(clut, 2, 512, g_rec); fwrite(cbp, 4, 2, g_rec);
    }
    // Context/env registers from the state blob are not parsed; the game rewrites them every frame.
    int frame = 0; long transfers[4] = {};
    auto R = [&](uint32_t o) { uint64_t v; memcpy(&v, &regs[o], 8); return v; };
    while (p < (size_t)n && frame < maxFrames)
    {
        uint8_t id = d[p++];
        if (id == 0) {
            uint8_t path = d[p++]; uint32_t sz; memcpy(&sz, &d[p], 4); p += 4;
            if (path < 4) transfers[path]++;
            gs.processGIFPacket(&d[p], sz); p += sz;
        } else if (id == 1) {
            p += 1; ++frame;
            cpu->Flush();
            GSPresentationRequest req{}; req.pmode = R(0); req.smode2 = R(0x20); req.dispfb1 = R(0x70); req.display1 = R(0x80);
            req.dispfb2 = R(0x90); req.display2 = R(0xa0); req.bgcolor = R(0xe0);
            rec(8, &req, sizeof req);
            const uint64_t fb = (R(0) & 2) ? R(0x90) : R(0x70), disp = (R(0) & 2) ? R(0xa0) : R(0x80);
            const uint32_t fbp = (fb & 0x1ff) * 32, fbw = (fb >> 9) & 0x3f, psm = (fb >> 15) & 0x1f;
            const uint32_t w = (((disp >> 32) & 0xfff) + 1) / (((disp >> 23) & 0xf) + 1), h = ((disp >> 44) & 0x7ff) + 1;
            char name[600]; snprintf(name, sizeof name, "%s/f%03d.ppm", out.c_str(), frame);
            FILE *o = fopen(name, "wb"); fprintf(o, "P6 %u %u 255\n", w, h);
            for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
                uint32_t c = HavenGsAddr::read(vram.data(), psm, fbp, fbw, x, y);
                uint8_t rgb[3];
                if (psm == 0 || psm == 1) { rgb[0] = c; rgb[1] = c >> 8; rgb[2] = c >> 16; }
                else { rgb[0] = (c & 31) << 3; rgb[1] = ((c >> 5) & 31) << 3; rgb[2] = ((c >> 10) & 31) << 3; }
                fwrite(rgb, 1, 3, o);
            }
            fclose(o);
            printf("frame %d fbp %u fbw %u psm %u %ux%u transfers p1 %ld p2 %ld p3 %ld\n", frame, fbp, fbw, psm, w, h, transfers[0], transfers[1], transfers[2]);
        } else if (id == 2) { p += 4; }
        else if (id == 3) { memcpy(regs.data(), &d[p], 8192); p += 8192; }
        else { printf("bad packet id %u at %zu\n", id, p - 1); break; }
    }
    fclose(g_rec);
}
