// Replays captured VU1 runs and reports the primitives each run sends to the GS.
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/ps2_memory.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <map>
#include <vector>
#include <algorithm>
#include <atomic>
struct Sink : GSRasterBackend {
    std::vector<GSPrimitiveBatch> prims;
    void Initialize(uint8_t*, uint32_t) override {}
    void Reset() override {}
    void Submit(const GSPrimitiveBatch &b) override { prims.push_back(b); }
    void LoadClut(const GSTex0Reg&, const GSTexClutReg&) override {}
    void BeginTransfer(const GSTransferCommand&) override {}
    void UploadImage(const uint8_t*, uint32_t) override {}
    void Flush() override {}
    void TextureFlush() override {}
    void Sync(GSSyncReason) override {}
    PresentationFrame Present(const GSPresentationRequest&) override { return {}; }
    bool ClearFramebuffer(const GSContext&, uint32_t) override { return true; }
    uint32_t ConsumeLocalToHostBytes(uint8_t*, uint32_t) override { return 0; }
    uint32_t ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const override { return 0; }
    void WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void SnapshotVram(std::vector<uint8_t>&) const override {}
    GSTransferSnapshot GetTransferSnapshot() const override { return {}; }
};
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    const long only = argc > 2 ? atol(argv[2]) : -1;
    uint32_t h[4]; if (fread(h, 4, 4, f) != 4) return 1;
    if (h[2] != sizeof(VU1State)) { printf("state size %u vs %zu\n", h[2], sizeof(VU1State)); return 1; }
    std::map<uint64_t, std::vector<uint8_t>> codes;
    std::vector<uint8_t> data(16384);
    GS gs; auto sinkOwn = std::make_unique<Sink>(); Sink *sink = sinkOwn.get(); gs.setRasterBackend(std::move(sinkOwn));
    static std::vector<uint8_t> vram(4 * 1024 * 1024); gs.init(vram.data(), (uint32_t)vram.size(), nullptr);
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    for (long run = 0;; ++run) {
        uint32_t hd[4]; if (fread(hd, 4, 4, f) != 4) break;
        uint64_t hash; if (fread(&hash, 8, 1, f) != 1) break;
        VU1State st; if (fread(&st, sizeof st, 1, f) != 1) break;
        if (hd[3]) { std::vector<uint8_t> c(hd[1]); if (fread(c.data(), 1, hd[1], f) != hd[1]) break; codes[hash] = c; }
        data.resize(hd[2]); if (fread(data.data(), 1, hd[2], f) != hd[2]) break;
        if (only >= 0 && run != only) continue;
        auto &code = codes[hash];
        sink->prims.clear();
        vu.reset();
        vu.state() = st;
        const uint32_t pc = st.pc;
        if (getenv("TRACE") && run == only)
        {
            uint32_t last = 0xffffffff;
            for (int step = 0; step < 4000; ++step)
            {
                vu.resume(code.data(), (uint32_t)code.size(), data.data(), (uint32_t)data.size(), gs, nullptr, st.top, st.itop, 1u);
                const auto &s2 = vu.state();
                if (s2.pc != last)
                    printf("pc %04x vi1 %d vi11 %d vi12 %d vi15 %d ebit %d\n", s2.pc, s2.vi[1], s2.vi[11], s2.vi[12], s2.vi[15], (int)s2.ebit);
                last = s2.pc;
                if (s2.ebit || s2.stoppedByD || s2.stoppedByT) break;
            }
        }
        else
        vu.resume(code.data(), (uint32_t)code.size(), data.data(), (uint32_t)data.size(), gs, nullptr, st.top, st.itop, 2000000u);
        size_t n = sink->prims.size();
        if (getenv("VERBOSE") && run < atoi(getenv("VERBOSE")))
            printf("run %ld code %08x pc 0x%x top 0x%x itop 0x%x -> end pc 0x%x ebit %d cycles %llu prims %zu\n", run, (uint32_t)hash, pc, st.top, st.itop, vu.state().pc, (int)vu.state().ebit,
                   (unsigned long long)(vu.state().cycles - st.cycles), n);
        if (!n) continue;
        float x0=1e9,x1=-1e9,y0=1e9,y1=-1e9; std::map<uint32_t,int> texs;
        for (auto &b : sink->prims) { int nv = b.vertexCount; for (int i=0;i<nv;++i){x0=std::min(x0,b.vertices[i].x);x1=std::max(x1,b.vertices[i].x);y0=std::min(y0,b.vertices[i].y);y1=std::max(y1,b.vertices[i].y);} texs[b.state.prim.type]++; }
        printf("run %ld code %08x pc 0x%x -> %zu prims, tex %u, xy %.1f..%.1f , %.1f..%.1f z %.0f q %.4f s %.3f types", run, (uint32_t)hash, pc, n, sink->prims[0].state.context.tex0.tbp0, x0, x1, y0, y1,
               sink->prims[0].vertices[0].z, sink->prims[0].vertices[0].q, sink->prims[0].vertices[0].s);
        for (auto &t : texs) printf(" %u:%d", t.first, t.second);
        printf("\n");
    }
}

// link stubs: the harness never builds these
PS2Memory::PS2Memory() {}
PS2Memory::~PS2Memory() {}
void PS2Memory::submitGifPacket(GifPathId, const unsigned char *, unsigned int, bool, bool) {}
Ps2Ipu::Ps2Ipu() {}
