// Replays captured VU1 runs and reports the primitives each run sends to the GS.
#include "runtime/ps2_vu1.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_backend.h"
#include "runtime/ps2_memory.h"
#include <cstdio>
#include <chrono>
#include <map>
#include <cstdint>
#include <climits>
static std::map<uint64_t,std::pair<double,long>> g_t; static double g_total=0;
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
#ifdef HAVEN_AOT_GENERATOR
void havenAotEmit(const char *);
void havenSeqEmit(const char *, const char *);
void havenBlkEmit(const char *, const char *, const char *);
#endif
static int benchOne(int argc, char **argv);
int main(int argc, char **argv)
{
    int r = 0;
    if (getenv("MULTI")) { for (int i = 1; i < argc; ++i) { char *a[2] = {argv[0], argv[i]}; r |= benchOne(2, a); } }
    else r = benchOne(argc, argv);
#ifdef HAVEN_AOT_GENERATOR
    if (getenv("AOTGEN")) havenAotEmit(getenv("AOTGEN"));
    if (getenv("SEQGEN")) havenSeqEmit(getenv("SEQGEN"), getenv("SEQIMAGES"));
    if (getenv("BLKGEN")) havenBlkEmit(getenv("BLKGEN"), getenv("BLKIMAGES"), getenv("AOTINL"));
#endif
    return r;
}
static int benchOne(int argc, char **argv)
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
        if (const char *pk = getenv("POKE")) { const char *p = pk; unsigned q, c; float v; int n; while (sscanf(p, "%u,%u,%f%n", &q, &c, &v, &n) == 3) { memcpy(&data[q * 16 + c * 4], &v, 4); p += n; if (*p == ';') ++p; else break; } }
        static const char *onlyHash = getenv("ONLYHASH"); if (onlyHash && hash != strtoull(onlyHash, nullptr, 16)) continue;
        auto &code = codes[hash];
        sink->prims.clear();
        st.cycles = 0;
        if (getenv("RESETRUN")) vu.reset();
        if (getenv("FORCEVI12")) st.vi[12] = atoi(getenv("FORCEVI12")) == 2 ? 1 : 0;
        vu.state() = st;
        const uint32_t pc = st.pc;
        if (getenv("WATCHZ") && run == only)
        {
            // full run on a copy to find where the bad value lands
            std::vector<uint8_t> d2 = data; VU1Interpreter v2(VU1Interpreter::Unit::VU1); v2.state() = st;
            v2.resume(code.data(), (uint32_t)code.size(), d2.data(), (uint32_t)d2.size(), gs, nullptr, st.top, st.itop, 2000000u);
            const uint32_t want = (uint32_t)strtoul(getenv("WATCHZ"), nullptr, 16);
            std::vector<uint32_t> addrs;
            for (uint32_t a = 0; a + 4 <= d2.size(); a += 4) { uint32_t w; memcpy(&w, &d2[a], 4); if (w == want) addrs.push_back(a); }
            printf("value %08x found at:", want); for (auto a : addrs) printf(" q%u.%c", a / 16, "xyzw"[(a / 4) & 3]); printf("\n");
            sink->prims.clear();
            std::vector<uint32_t> prevw(addrs.size());
            for (size_t k = 0; k < addrs.size(); ++k) memcpy(&prevw[k], &data[addrs[k]], 4);
            for (int step = 0; step < 200000; ++step)
            {
                const uint32_t pcBefore = vu.state().pc;
                vu.resume(code.data(), (uint32_t)code.size(), data.data(), (uint32_t)data.size(), gs, nullptr, st.top, st.itop, 1u);
                const auto &s2 = vu.state();
                for (size_t k = 0; k < addrs.size(); ++k) { uint32_t w; memcpy(&w, &data[addrs[k]], 4); if (w != prevw[k]) { printf("step %d pc %04x->%04x wrote q%u.%c = %08x (vf7 %g %g %g %g, vf10 %g %g %g %g, Q %g)\n", step, pcBefore, s2.pc, addrs[k]/16, "xyzw"[(addrs[k]/4)&3], w,
                    s2.vf[7][0], s2.vf[7][1], s2.vf[7][2], s2.vf[7][3], s2.vf[10][0], s2.vf[10][1], s2.vf[10][2], s2.vf[10][3], s2.q); prevw[k] = w; } }
                if (s2.ebit || s2.stoppedByD || s2.stoppedByT) break;
            }
        }
        else if (getenv("TRACE") && run == only)
        {
            uint32_t last = 0xffffffff;
            for (int step = 0; step < 4000; ++step)
            {
                vu.resume(code.data(), (uint32_t)code.size(), data.data(), (uint32_t)data.size(), gs, nullptr, st.top, st.itop, 1u);
                const auto &s2 = vu.state();
                if (getenv("TRACE2")) { uint64_t hh=1469598103934665603ull; const uint8_t*bb=(const uint8_t*)s2.vf; for(size_t i=0;i<sizeof s2.vf;i++){hh^=bb[i];hh*=1099511628211ull;} for(int r=0;r<32;r++){} printf("step %d pc %04x vfh %016llx q %08x p %08x vi %d %d %d %d\n", step, s2.pc, (unsigned long long)hh, *(const uint32_t*)&s2.q, *(const uint32_t*)&s2.p, s2.vi[1], s2.vi[2], s2.vi[3], s2.vi[4]); }
                else if (s2.pc != last)
                    printf("pc %04x vi1 %d vi11 %d vi12 %d vi15 %d ebit %d\n", s2.pc, s2.vi[1], s2.vi[11], s2.vi[12], s2.vi[15], (int)s2.ebit);
                last = s2.pc;
                if (s2.ebit || s2.stoppedByD || s2.stoppedByT) break;
            }
        }
        else {
        auto t0=std::chrono::steady_clock::now();
        vu.resume(code.data(), (uint32_t)code.size(), data.data(), (uint32_t)data.size(), gs, nullptr, st.top, st.itop, 2000000u);
        double dt=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count(); g_total+=dt; auto&e=g_t[hash]; e.first+=dt; e.second++;
        if (getenv("DIGEST")) { uint64_t h=1469598103934665603ull; auto mix=[&](const void*p,size_t n){const uint8_t*b=(const uint8_t*)p; for(size_t i=0;i<n;i++){h^=b[i];h*=1099511628211ull;}};
            VU1State fs = vu.state(); fs.status &= 0x03Fu; mix(&fs,sizeof fs); mix(data.data(),data.size()); for(auto&b:sink->prims){ mix(&b.vertexCount,sizeof b.vertexCount); for(int i=0;i<b.vertexCount;i++) mix(&b.vertices[i],sizeof b.vertices[i]); mix(&b.state.prim,sizeof b.state.prim);} 
            printf("%ld %016llx %zu\n",run,(unsigned long long)h,sink->prims.size()); }
        if (getenv("DUMPREGS")) { const VU1State &fs = vu.state(); for (int r=0;r<32;r++) printf("vf%d %08x %08x %08x %08x\n", r, *(const uint32_t*)&fs.vf[r][0], *(const uint32_t*)&fs.vf[r][1], *(const uint32_t*)&fs.vf[r][2], *(const uint32_t*)&fs.vf[r][3]); for (int r=0;r<16;r++) printf("vi%d %d\n", r, (int)fs.vi[r]); printf("q %08x p %08x mac %x status %x clip %x cyc %llu\n", *(const uint32_t*)&fs.q, *(const uint32_t*)&fs.p, fs.mac, fs.status, fs.clip, (unsigned long long)fs.cycles); }
        if (getenv("OUTDIGEST")) { uint64_t h=1469598103934665603ull, hp=h; auto mix=[&](uint64_t &hh, const void*p,size_t n){const uint8_t*b=(const uint8_t*)p; for(size_t i=0;i<n;i++){hh^=b[i];hh*=1099511628211ull;}};
            const VU1State &fs = vu.state(); mix(h,fs.vf,sizeof fs.vf); mix(h,fs.vi,sizeof fs.vi); mix(h,data.data(),data.size());
            for(auto&b:sink->prims){ mix(hp,&b.vertexCount,sizeof b.vertexCount); for(int i=0;i<b.vertexCount;i++) mix(hp,&b.vertices[i],sizeof b.vertices[i]); mix(hp,&b.state.prim,sizeof b.state.prim);}
            if (getenv("DUMPALL")) for(auto&b:sink->prims){ printf("P type %u n %u:", (unsigned)b.state.prim.type, (unsigned)b.vertexCount); for(int i=0;i<b.vertexCount;i++){auto&v=b.vertices[i]; printf(" [%.2f %.2f %.0f s%.3f t%.3f q%.3f c%02x%02x%02x%02x u%u v%u f%u]", v.x,v.y,v.z,v.s,v.t,v.q,v.r,v.g,v.b,v.a,(unsigned)v.u,(unsigned)v.v,(unsigned)v.fog);} printf(" prim %08x\n", *(const uint32_t*)&b.state.prim);}
            printf("%ld %016llx gif %016llx regsmem %016llx %zu\n",run,(unsigned long long)hash,(unsigned long long)hp,(unsigned long long)h,sink->prims.size()); continue; }
        if (getenv("BENCH")) continue; }
        if (getenv("DUMPKICK") && run == only)
        {
            uint32_t a = (uint32_t)(vu.state().vi[14] & 0x3FF);
            printf("kick @q%u\n", a);
            for (uint32_t k = 0; k < 14; ++k) { uint32_t w[4]; memcpy(w, &data[((a + k) & 0x3FF) * 16], 16); printf("  q%u %08x %08x %08x %08x\n", (a + k) & 0x3FF, w[0], w[1], w[2], w[3]); }
        }
        size_t n = sink->prims.size();
        if (getenv("VERBOSE") && run < atoi(getenv("VERBOSE")))
            if (getenv("DUMPV")) for (size_t k = 0; k < std::min<size_t>(n, 4); ++k) { auto &b = sink->prims[k]; for (int i = 0; i < b.vertexCount; ++i) printf("   v x %.3f y %.3f z %.0f (0x%08x)\n", b.vertices[i].x, b.vertices[i].y, b.vertices[i].z, (unsigned)(uint64_t)b.vertices[i].z); }
        printf("run %ld code %08x pc 0x%x top 0x%x itop 0x%x -> end pc 0x%x ebit %d cycles %llu prims %zu\n", run, (uint32_t)hash, pc, st.top, st.itop, vu.state().pc, (int)vu.state().ebit,
                   (unsigned long long)(vu.state().cycles - st.cycles), n);
        if (!n) continue;
        float x0=1e9,x1=-1e9,y0=1e9,y1=-1e9; std::map<uint32_t,int> texs;
        for (auto &b : sink->prims) { int nv = b.vertexCount; for (int i=0;i<nv;++i){x0=std::min(x0,b.vertices[i].x);x1=std::max(x1,b.vertices[i].x);y0=std::min(y0,b.vertices[i].y);y1=std::max(y1,b.vertices[i].y);} texs[b.state.prim.type]++; }
        if (getenv("DUMPV")) for (size_t k = 0; k < std::min<size_t>(n, 4); ++k) { auto &b = sink->prims[k]; for (int i = 0; i < b.vertexCount; ++i) printf("   v x %.3f y %.3f z %.0f (0x%08x)\n", b.vertices[i].x, b.vertices[i].y, b.vertices[i].z, (unsigned)(uint64_t)b.vertices[i].z); }
        printf("run %ld code %08x pc 0x%x -> %zu prims, tex %u, xy %.1f..%.1f , %.1f..%.1f z %.0f q %.4f s %.3f types", run, (uint32_t)hash, pc, n, sink->prims[0].state.context.tex0.tbp0, x0, x1, y0, y1,
               sink->prims[0].vertices[0].z, sink->prims[0].vertices[0].q, sink->prims[0].vertices[0].s);
        for (auto &t : texs) printf(" %u:%d", t.first, t.second);
        printf("\n");
    }
    fprintf(stderr,"total %.1f ms\n",g_total*1e3); for(auto&kv:g_t) fprintf(stderr,"  %016llx runs %ld  %.1f ms  %.2f us/run\n",(unsigned long long)kv.first,kv.second.second,kv.second.first*1e3,kv.second.first*1e6/kv.second.second);
    return 0;
}

// link stubs: the harness never builds these
PS2Memory::PS2Memory() {}
PS2Memory::~PS2Memory() {}
void PS2Memory::submitGifPacket(GifPathId, const unsigned char *, unsigned int, bool, bool) {}
Ps2Ipu::Ps2Ipu() {}
