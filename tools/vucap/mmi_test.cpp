#include "../haven_mmi.inl"
#include <cstdio>
#include <random>
#include <smmintrin.h>
#include <tmmintrin.h>
struct Ctx { __m128i r[32]; uint64_t hi, lo, hi1, lo1; uint32_t sa; };
static uint32_t mmi(uint32_t funct, uint32_t sub, uint32_t rs, uint32_t rt, uint32_t rd) { return (0x1Cu << 26) | (rs << 21) | (rt << 16) | (rd << 11) | (sub << 6) | funct; }
static HavenMmi::V vget(Ctx &c, int r) { return HavenMmi::get(&c, r); }
int fails = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++fails; printf("FAIL %s: ", #cond); printf(__VA_ARGS__); printf("\n"); } } while (0)
int main() {
    Ctx c{}; std::mt19937 rng(1);
    auto rnd = [&](int r) { uint32_t w[4] = {rng(), rng(), rng(), rng()}; memcpy(&c.r[r], w, 16); };
    for (int it = 0; it < 2000; ++it) {
        rnd(1); rnd(2); c.hi = ((uint64_t)rng()<<32)|rng(); c.lo = ((uint64_t)rng()<<32)|rng(); c.hi1 = ((uint64_t)rng()<<32)|rng(); c.lo1 = ((uint64_t)rng()<<32)|rng();
        HavenMmi::V s = vget(c, 1), t = vget(c, 2);
        // PMULTH
        HavenMmi::exec(&c, mmi(0x09, 28, 1, 2, 3));
        HavenMmi::V d = vget(c, 3), lo = HavenMmi::lo128(&c), hi = HavenMmi::hi128(&c);
        for (int i = 0; i < 8; ++i) { int32_t p = s.sh[i] * t.sh[i]; uint32_t got = (i == 0) ? lo.uw[0] : (i == 1) ? lo.uw[1] : (i == 2) ? hi.uw[0] : (i == 3) ? hi.uw[1] : (i == 4) ? lo.uw[2] : (i == 5) ? lo.uw[3] : (i == 6) ? hi.uw[2] : hi.uw[3]; CHECK((uint32_t)p == got, "pmulth %d", i); }
        CHECK(d.sw[0] == s.sh[0]*t.sh[0] && d.sw[1] == s.sh[2]*t.sh[2] && d.sw[2] == s.sh[4]*t.sh[4] && d.sw[3] == s.sh[6]*t.sh[6], "pmulth rd");
        // PMADDH accumulates
        HavenMmi::V lo0 = HavenMmi::lo128(&c);
        HavenMmi::exec(&c, mmi(0x09, 16, 1, 2, 4));
        HavenMmi::V lo2 = HavenMmi::lo128(&c);
        CHECK(lo2.uw[0] == lo0.uw[0] + (uint32_t)(s.sh[0]*t.sh[0]), "pmaddh");
        // byte/halfword/word moves vs SSE (known-good macros)
        auto eq = [&](uint32_t raw, __m128i want, const char *n) { HavenMmi::exec(&c, raw); __m128i got = c.r[5]; CHECK(!memcmp(&got, &want, 16), "%s", n); };
        __m128i S = c.r[1], T = c.r[2];
        eq(mmi(0x08, 26, 1, 2, 5), _mm_unpacklo_epi8(T, S), "pextlb");
        eq(mmi(0x28, 26, 1, 2, 5), _mm_unpackhi_epi8(T, S), "pextub");
        eq(mmi(0x08, 22, 1, 2, 5), _mm_unpacklo_epi16(T, S), "pextlh");
        eq(mmi(0x08, 18, 1, 2, 5), _mm_unpacklo_epi32(T, S), "pextlw");
        eq(mmi(0x28, 18, 1, 2, 5), _mm_unpackhi_epi32(T, S), "pextuw");
        eq(mmi(0x08, 0, 1, 2, 5), _mm_add_epi32(S, T), "paddw");
        eq(mmi(0x08, 20, 1, 2, 5), _mm_adds_epi16(S, T), "paddsh");
        eq(mmi(0x28, 20, 1, 2, 5), _mm_adds_epu16(S, T), "padduh");
        eq(mmi(0x28, 24, 1, 2, 5), _mm_adds_epu8(S, T), "paddub");
        eq(mmi(0x08, 3, 1, 2, 5), _mm_max_epi32(S, T), "pmaxw");
        eq(mmi(0x28, 3, 1, 2, 5), _mm_min_epi32(S, T), "pminw");
        eq(mmi(0x08, 2, 1, 2, 5), _mm_cmpgt_epi32(S, T), "pcgtw");
        eq(mmi(0x09, 14, 1, 2, 5), _mm_unpacklo_epi64(T, S), "pcpyld");
        eq(mmi(0x29, 14, 1, 2, 5), _mm_unpackhi_epi64(S, T), "pcpyud");
        eq(mmi(0x09, 30, 0, 2, 5), _mm_shuffle_epi32(T, _MM_SHUFFLE(3, 0, 1, 2)), "pexew");
        eq(mmi(0x29, 30, 0, 2, 5), _mm_shuffle_epi32(T, _MM_SHUFFLE(3, 1, 2, 0)), "pexcw");
        eq(mmi(0x09, 31, 0, 2, 5), _mm_shuffle_epi32(T, _MM_SHUFFLE(3, 0, 2, 1)), "prot3w");
        eq(mmi(0x09, 26, 0, 2, 5), _mm_shufflehi_epi16(_mm_shufflelo_epi16(T, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2)), "pexeh");
        eq(mmi(0x29, 26, 0, 2, 5), _mm_shufflehi_epi16(_mm_shufflelo_epi16(T, _MM_SHUFFLE(3, 1, 2, 0)), _MM_SHUFFLE(3, 1, 2, 0)), "pexch");
        eq(mmi(0x09, 27, 0, 2, 5), _mm_shufflehi_epi16(_mm_shufflelo_epi16(T, _MM_SHUFFLE(0, 1, 2, 3)), _MM_SHUFFLE(0, 1, 2, 3)), "prevh");
        eq(mmi(0x09, 10, 1, 2, 5), _mm_unpacklo_epi16(T, _mm_srli_si128(S, 8)), "pinth");
        eq(mmi(0x29, 10, 1, 2, 5), _mm_or_si128(_mm_and_si128(T, _mm_set1_epi32(0xFFFF)), _mm_slli_epi32(S, 16)), "pinteh");
        eq(mmi(0x3E, 8, 0, 2, 5), _mm_srli_epi32(T, 8), "psrlw");
        eq(mmi(0x37, 3, 0, 2, 5), _mm_srai_epi16(T, 3), "psrah");
        { __m128i m = _mm_setr_epi8(0,2,4,6,8,10,12,14,-1,-1,-1,-1,-1,-1,-1,-1); eq(mmi(0x08, 27, 1, 2, 5), _mm_unpacklo_epi64(_mm_shuffle_epi8(T, m), _mm_shuffle_epi8(S, m)), "ppacb"); }
        { __m128i m = _mm_setr_epi8(0,1,4,5,8,9,12,13,-1,-1,-1,-1,-1,-1,-1,-1); eq(mmi(0x08, 23, 1, 2, 5), _mm_unpacklo_epi64(_mm_shuffle_epi8(T, m), _mm_shuffle_epi8(S, m)), "ppach"); }
        for (uint32_t sa = 0; sa < 128; sa += 8) { c.sa = sa; __m128i want; { uint8_t b[32]; memcpy(b, &T, 16); memcpy(b + 16, &S, 16); uint8_t o[16]; for (int i = 0; i < 16; ++i) o[i] = b[i + sa / 8]; memcpy(&want, o, 16); } eq(mmi(0x28, 27, 1, 2, 5), want, "qfsrv"); }
        // PMFHI/PMFLO round trip
        HavenMmi::exec(&c, mmi(0x29, 8, 1, 0, 0)); HavenMmi::exec(&c, mmi(0x09, 8, 0, 0, 6)); CHECK(!memcmp(&c.r[6], &S, 16), "pmthi/pmfhi");
    }
    // Haven's Wfx3ReadBilinearPixel2Asm + Wfx3Eval tail with four grey texels and weights -> packed colour
    {
        Ctx k{};
        auto setw = [&](int r, uint64_t v) { k.r[r] = _mm_set_epi64x(0, (long long)v); };
        uint32_t texel = 0x80A0B0C0; // a b g r
        for (int r = 4; r <= 7; ++r) setw(r, texel);
        setw(8, 192); setw(10, 64); setw(9, 224); setw(11, 32); // fractions
        const uint32_t prog[] = {0x70042688, 0x70052e88, 0x70063688, 0x70073e88, 0x70042688, 0x70052e88, 0x70063688, 0x70073e88,
                                 0x71084488, 0x71294c88, 0x714a5488, 0x716b5c88, 0x71084488, 0x71294c88, 0x714a5488, 0x716b5c88,
                                 0x714b6709, 0x710b6f09, 0x71497709, 0x71097f09, 0x700c623e, 0x700d6a3e, 0x700e723e, 0x700f7a3e,
                                 0x71841709, 0x71a51409, 0x71c61409, 0x71e71409, 0x7002123e, 0x70021789, 0x700215c8, 0x700226c8};
        for (uint32_t w : prog) HavenMmi::exec(&k, w);
        uint32_t packed; memcpy(&packed, &k.r[4], 4);
        uint32_t v2[4]; memcpy(v2, &k.r[2], 16);
        printf("bilinear words before pack: %08x %08x %08x %08x -> packed %08x (texel %08x)\n", v2[0], v2[1], v2[2], v2[3], packed, texel);
    }
    printf(fails ? "%d FAILURES\n" : "all MMI checks passed\n", fails);
}
