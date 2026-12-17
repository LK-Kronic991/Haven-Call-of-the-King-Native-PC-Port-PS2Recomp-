// Summarise the draws of the last frame of an HGSR recording: distinct texture/prim states with counts.
#include "runtime/gs/gs_cpu_backend.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>
std::atomic<int> g_havenVu1Capture{0};
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    int wantFrame = argc > 2 ? atoi(argv[2]) : 1;
    float rx0 = argc > 3 ? atof(argv[3]) : 0, ry0 = argc > 4 ? atof(argv[4]) : 0, rx1 = argc > 5 ? atof(argv[5]) : 1e9, ry1 = argc > 6 ? atof(argv[6]) : 1e9;
    uint32_t h[8]; fread(h, 4, 8, f);
    std::vector<uint8_t> v(h[2]); fread(v.data(), 1, v.size(), f);
    uint16_t clut[512]; uint32_t cbp[2]; fread(clut, 2, 512, f); fread(cbp, 4, 2, f);
    int frame = 0;
    struct Agg { long n = 0; int rmin=255,rmax=0,gmin=255,gmax=0,bmin=255,bmax=0,amin=255,amax=0; double qmin=1e30,qmax=-1e30; long order=0; };
    std::map<std::string, Agg> m; long idx = 0;
    std::vector<uint8_t> pl;
    for (;;)
    {
        uint8_t k; uint32_t sz;
        if (fread(&k, 1, 1, f) != 1 || fread(&sz, 4, 1, f) != 1) break;
        pl.resize(sz); fread(pl.data(), 1, sz, f);
        if (k == 8) { ++frame; continue; }
        if (frame != wantFrame - 1) { continue; }
        ++idx;
        if (k == 2) { GSTex0Reg t; GSTexClutReg c; memcpy(&t, pl.data(), sizeof t); memcpy(&c, pl.data()+sizeof t, sizeof c);
            if (argc > 7) printf("LOADCLUT cbp %u cpsm %u csm %u csa %u cld %u psm %u\n", t.cbp, t.cpsm, t.csm, t.csa, t.cld, t.psm); continue; }
        if (k == 3 && argc > 7) { GSTransferCommand t; memcpy(&t, pl.data(), sizeof t); printf("XFER dbp %u dbw %u dpsm %u %ux%u at %u,%u dir %u\n", t.bitbltbuf.dbp, t.bitbltbuf.dbw, t.bitbltbuf.dpsm, t.trxreg.rrw, t.trxreg.rrh, t.trxpos.dsax, t.trxpos.dsay, t.direction); continue; }
        if (k != 1) continue;
        GSPrimitiveBatch b; memcpy(&b, pl.data(), sizeof b);
        const auto &s = b.state; const auto &c = s.context;
        float cx = 0, cy = 0; for (int i = 0; i < b.vertexCount; ++i) { cx += b.vertices[i].x; cy += b.vertices[i].y; }
        cx /= b.vertexCount; cy /= b.vertexCount;
        cx -= c.xyoffset.ofx / 16.0f; cy -= c.xyoffset.ofy / 16.0f;
        if (cx < rx0 || cx > rx1 || cy < ry0 || cy > ry1) continue;
        char key[400];
        snprintf(key, sizeof key, "type %u tme %d abe %d fst %d iip %d | fb %u z %u | tex tbp %u tbw %u psm %u tw %u th %u tcc %u tfx %u cbp %u cpsm %u csm %u csa %u | tex1 %llx alpha %llx test %llx clamp %llx texa %u/%u/%u",
                 s.prim.type, s.prim.tme, s.prim.abe, s.prim.fst, s.prim.iip, c.frame.fbp, c.zbuf.zbp, c.tex0.tbp0, c.tex0.tbw, c.tex0.psm, c.tex0.tw, c.tex0.th, c.tex0.tcc, c.tex0.tfx, c.tex0.cbp, c.tex0.cpsm, c.tex0.csm, c.tex0.csa,
                 (unsigned long long)c.tex1, (unsigned long long)c.alpha, (unsigned long long)c.test, (unsigned long long)c.clamp, s.texa.ta0, s.texa.aem, s.texa.ta1);
        Agg &a = m[key]; if (!a.n) a.order = idx; ++a.n;
        for (int i = 0; i < b.vertexCount; ++i) { auto &x = b.vertices[i];
            a.rmin = std::min<int>(a.rmin, x.r); a.rmax = std::max<int>(a.rmax, x.r); a.gmin = std::min<int>(a.gmin, x.g); a.gmax = std::max<int>(a.gmax, x.g);
            a.bmin = std::min<int>(a.bmin, x.b); a.bmax = std::max<int>(a.bmax, x.b); a.amin = std::min<int>(a.amin, x.a); a.amax = std::max<int>(a.amax, x.a);
            a.qmin = std::min<double>(a.qmin, x.q); a.qmax = std::max<double>(a.qmax, x.q); }
    }
    std::vector<std::pair<long, std::string>> o; for (auto &[k, a] : m) o.push_back({a.order, k});
    std::sort(o.begin(), o.end());
    for (auto &[ord, k] : o) { auto &a = m[k]; printf("%6ld x%-5ld rgba %d-%d %d-%d %d-%d %d-%d q %.3g..%.3g | %s\n", ord, a.n, a.rmin, a.rmax, a.gmin, a.gmax, a.bmin, a.bmax, a.amin, a.amax, a.qmin, a.qmax, k.c_str()); }
}
