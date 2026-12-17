// haven-local: fast VIF1 UNPACK (included by ps2_vif1_interpreter.cpp, patch 45 in apply_runtime_patches.py).
// Same result as the upstream per-field loop, but each vector is decoded and merged with SSE. The upstream loop
// wrote 4-byte lanes and read them back as 8 bytes, which stalls the CPU on every vector (~20% of the VU1 worker).
// Returns false (nothing written) for the cases it leaves to the upstream loop: the additive/difference modes and the
// unknown formats. PS2X_FAST_UNPACK=0 turns it off.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <smmintrin.h>

namespace
{
    template <int VN, int VL, bool ZEXT>
    inline __m128i havenUnpackVec(const uint8_t *s) // reads exactly the vector's bytes
    {
        if constexpr (VL == 0)
        {
            if constexpr (VN == 0) { int32_t v; std::memcpy(&v, s, 4); return _mm_set1_epi32(v); }
            else if constexpr (VN == 1) return _mm_loadl_epi64(reinterpret_cast<const __m128i *>(s));
            else if constexpr (VN == 2)
            {
                int32_t z; std::memcpy(&z, s + 8, 4);
                return _mm_insert_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(s)), z, 2);
            }
            else return _mm_loadu_si128(reinterpret_cast<const __m128i *>(s));
        }
        else if constexpr (VL == 1)
        {
            __m128i v;
            if constexpr (VN == 0) { uint16_t a; std::memcpy(&a, s, 2); v = _mm_set1_epi16(static_cast<short>(a)); }
            else if constexpr (VN == 1) { int32_t a; std::memcpy(&a, s, 4); v = _mm_cvtsi32_si128(a); }
            else if constexpr (VN == 2)
            {
                int32_t a; uint16_t b; std::memcpy(&a, s, 4); std::memcpy(&b, s + 4, 2);
                v = _mm_insert_epi16(_mm_cvtsi32_si128(a), b, 2);
            }
            else v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(s));
            return ZEXT ? _mm_cvtepu16_epi32(v) : _mm_cvtepi16_epi32(v);
        }
        else if constexpr (VL == 2)
        {
            uint32_t a = 0;
            if constexpr (VN == 0) a = s[0] * 0x01010101u;
            else if constexpr (VN == 1) { uint16_t h; std::memcpy(&h, s, 2); a = h; }
            else if constexpr (VN == 2) { uint16_t h; std::memcpy(&h, s, 2); a = h | (static_cast<uint32_t>(s[2]) << 16); }
            else std::memcpy(&a, s, 4);
            const __m128i v = _mm_cvtsi32_si128(static_cast<int>(a));
            return ZEXT ? _mm_cvtepu8_epi32(v) : _mm_cvtepi8_epi32(v);
        }
        else // V4-5
        {
            uint16_t p; std::memcpy(&p, s, 2);
            return _mm_setr_epi32(p & 0x1F, (p >> 5) & 0x1F, (p >> 10) & 0x1F, (p >> 15) & 1);
        }
    }

    struct HavenUnpackArgs
    {
        uint8_t *vuData;
        const uint8_t *src;
        uint32_t stride, writes, sources, cl, wl, vuAddr;
        // per write cycle (0..3): which lanes take the data / keep the old value, and the row/col fill for the rest
        __m128i data[4], keep[4], fill[4];
        __m128i keepNoSrc[4], fillNoSrc[4]; // cycles without source data
        bool plain;                         // all four lanes always take the data
    };

    template <int VN, int VL, bool ZEXT>
    void havenUnpackRun(const HavenUnpackArgs &a)
    {
        const uint8_t *s = a.src;
        if (a.plain)
        {
            uint32_t dest = a.vuAddr, cyc = 0;
            const uint32_t skip = a.cl - a.wl;
            for (uint32_t i = 0; i < a.writes; ++i, s += a.stride)
            {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(a.vuData + (dest & 0x3FFu) * 16u), havenUnpackVec<VN, VL, ZEXT>(s));
                ++dest;
                if (++cyc == a.wl) { cyc = 0; dest += skip; }
            }
            return;
        }
        const bool skipping = a.cl >= a.wl;
        const uint32_t skip = skipping ? a.cl - a.wl : 0u;
        uint32_t dest = a.vuAddr, cyc = 0, used = 0;
        for (uint32_t i = 0; i < a.writes; ++i)
        {
            __m128i *d = reinterpret_cast<__m128i *>(a.vuData + (dest & 0x3FFu) * 16u);
            const uint32_t m = cyc > 3u ? 3u : cyc;
            const __m128i old = _mm_loadu_si128(d);
            __m128i v;
            if ((skipping || cyc < a.cl) && used < a.sources)
            {
                v = _mm_or_si128(_mm_or_si128(_mm_and_si128(havenUnpackVec<VN, VL, ZEXT>(s), a.data[m]), a.fill[m]), _mm_and_si128(old, a.keep[m]));
                s += a.stride;
                ++used;
            }
            else
                v = _mm_or_si128(a.fillNoSrc[m], _mm_and_si128(old, a.keepNoSrc[m]));
            _mm_storeu_si128(d, v);
            ++dest;
            if (++cyc == a.wl) { cyc = 0; dest += skip; }
        }
    }

    template <int VL>
    void havenUnpackPick(const HavenUnpackArgs &a, uint32_t vn, bool zext)
    {
        switch (vn)
        {
        case 0: zext ? havenUnpackRun<0, VL, true>(a) : havenUnpackRun<0, VL, false>(a); break;
        case 1: zext ? havenUnpackRun<1, VL, true>(a) : havenUnpackRun<1, VL, false>(a); break;
        case 2: zext ? havenUnpackRun<2, VL, true>(a) : havenUnpackRun<2, VL, false>(a); break;
        default: zext ? havenUnpackRun<3, VL, true>(a) : havenUnpackRun<3, VL, false>(a); break;
        }
    }

    bool havenUnpackFast(uint8_t *vuData, const uint8_t *src, uint32_t vn, uint32_t vl, uint32_t stride, uint32_t writes,
                         uint32_t sources, uint32_t cl, uint32_t wl, uint32_t vuAddr, bool zext, bool maskOn, uint32_t mask,
                         uint32_t mode, const uint32_t *row, const uint32_t *col)
    {
        static const bool on = []() { const char *v = std::getenv("PS2X_FAST_UNPACK"); return !(v && v[0] == '0'); }();
        mode &= 3u;
        if (!on || mode == 1u || mode == 2u || (vl == 3u && vn != 3u))
            return false;
        HavenUnpackArgs a;
        a.vuData = vuData; a.src = src; a.stride = stride; a.writes = writes; a.sources = sources;
        a.cl = cl; a.wl = wl; a.vuAddr = vuAddr;
        const uint32_t lanes = (vn == 0u) ? 4u : vn + 1u; // V1 fills all four; V2/V3 leave the rest as it was
        a.plain = !maskOn && cl >= wl && lanes == 4u;
        if (!a.plain)
        {
            for (uint32_t c = 0; c < 4u; ++c)
            {
                alignas(16) uint32_t data[4], keep[4], fill[4], keep2[4], fill2[4];
                for (uint32_t f = 0; f < 4u; ++f)
                {
                    const uint32_t spec = maskOn ? (mask >> ((c * 4u + f) * 2u)) & 3u : 0u;
                    data[f] = (spec == 0u && f < lanes) ? ~0u : 0u;
                    keep[f] = (spec == 3u || (spec == 0u && f >= lanes)) ? ~0u : 0u;
                    fill[f] = spec == 1u ? row[f] : spec == 2u ? col[c] : 0u;
                    keep2[f] = spec == 3u ? ~0u : 0u;
                    fill2[f] = spec <= 1u ? row[f] : spec == 2u ? col[c] : 0u;
                }
                a.data[c] = _mm_load_si128(reinterpret_cast<const __m128i *>(data));
                a.keep[c] = _mm_load_si128(reinterpret_cast<const __m128i *>(keep));
                a.fill[c] = _mm_load_si128(reinterpret_cast<const __m128i *>(fill));
                a.keepNoSrc[c] = _mm_load_si128(reinterpret_cast<const __m128i *>(keep2));
                a.fillNoSrc[c] = _mm_load_si128(reinterpret_cast<const __m128i *>(fill2));
            }
        }
        switch (vl)
        {
        case 0: havenUnpackPick<0>(a, vn, zext); break;
        case 1: havenUnpackPick<1>(a, vn, zext); break;
        case 2: havenUnpackPick<2>(a, vn, zext); break;
        default: havenUnpackRun<3, 3, true>(a); break;
        }
        return true;
    }
}
