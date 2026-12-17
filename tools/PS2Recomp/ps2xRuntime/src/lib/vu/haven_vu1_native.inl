// haven-local: Native C++ (SSE) VU1 renderer replacements (OpenGOAL-style).
// Included by tools/haven_vu1_fast.inl inside ps2_vu1_core.cpp.
//
// Each renderer is matched by the exact FNV-1a 64-bit hash of its microcode region (cached once per
// VU1 code image in HavenAotImageTable), so unrecognized or modified microcode always falls back
// cleanly to the emulated VU1 path (compiled/rt blocks + AOT + fast interpreter).
//
// Environment controls:
//   PS2X_VU1_NATIVE=0      Disable all native VU1 renderers (fall back to emulated VU1).
//   PS2X_VU1_NATIVE_GIF=1  Force GIF-packet output instead of direct native GS batches (for testing).

#include <smmintrin.h> // SSE4.1
#include "runtime/gs/haven_native_draw.h"

namespace
{
    // Exact 64-bit FNV-1a hashes of Haven's VU1 microcode regions (checked once per uploaded image).
    constexpr uint64_t kHavenNativeHashSetup = 0xa05d24ad9beb48deull; // 0x0000..0x06e8: shared matrix/light setup
    constexpr uint64_t kHavenNativeHashClip  = 0xc2a7056443556d7full; // 0x06e8..0x1210: shared 3D frustum clipper
    constexpr uint64_t kHavenNativeHashMain  = 0xac3d20ab022edbbeull; // 0x1800..0x1de0: 01e021bf81e703bc main world
    constexpr uint64_t kHavenNativeHashLit   = 0xe1ebe19e9a0ae750ull; // 0x1800..0x1de8: 01fff93c81e703bc jump table + static lit
    constexpr uint64_t kHavenNativeHashSkin  = 0x6ba7783b26b52ef5ull; // 0x1de8..0x2220: 01fff93c81e703bc skinned lit
    constexpr uint64_t kHavenNativeHashPlanet = 0xec5c655d299e0f9cull; // 0x1800..0x26e0: 800002ff3f800000 planet

    enum HavenNativeFlags : uint32_t
    {
        kHavenNativeSetup = 1u << 0,
        kHavenNativeClip  = 1u << 1,
        kHavenNativeMain  = 1u << 2,
        kHavenNativeLit   = 1u << 3,
        kHavenNativeSkin  = 1u << 4, // only together with kHavenNativeLit (its jump table entry 0x1810)
        kHavenNativePlanet = 1u << 5,
        kHavenNativeC6 = 1u << 6,
        kHavenNativeC8 = 1u << 7,
        kHavenNativeE6 = 1u << 8,
        kHavenNativeTT = 1u << 9,
        kHavenNativeTTBig = 1u << 10,
        kHavenNativePoint = 1u << 11,
        kHavenNativeN1 = 1u << 12,
        kHavenNativeTerrain = 1u << 13,
        kHavenNativeN1Skin = 1u << 14,
        kHavenNativeE6Skin = 1u << 15,
        kHavenNativeMorph0060 = 1u << 16,
        kHavenNativeSetup0050 = 1u << 17,
        kHavenNativeMain1820 = 1u << 18,
        kHavenNativeMain1830 = 1u << 19,
        kHavenNativeE6A9 = 1u << 20,
        kHavenNativeShadowVol = 1u << 21,
    };

    inline uint64_t havenNativeHashRange(const uint8_t *code, uint32_t size, uint32_t start, uint32_t end)
    {
        if (end > size || start >= end)
            return 0ull;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = start; i + 8u <= end; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, code + i, 8);
            h = (h ^ w) * 1099511628211ull;
        }
        return h;
    }

    inline uint32_t havenNativeDetect(const uint8_t *code, uint32_t size)
    {
        uint32_t flags = 0u;
        if (havenNativeHashRange(code, size, 0x0000u, 0x06e8u) == kHavenNativeHashSetup)
            flags |= kHavenNativeSetup;
        if (havenNativeHashRange(code, size, 0x06e8u, 0x1210u) == kHavenNativeHashClip)
            flags |= kHavenNativeClip;
        if (havenNativeHashRange(code, size, 0x1800u, 0x1de0u) == kHavenNativeHashMain)
            flags |= kHavenNativeMain;
        if (havenNativeHashRange(code, size, 0x1800u, 0x1de8u) == kHavenNativeHashLit)
        {
            flags |= kHavenNativeLit;
            if (havenNativeHashRange(code, size, 0x1de8u, 0x2220u) == kHavenNativeHashSkin)
                flags |= kHavenNativeSkin;
        }
        if (havenNativeHashRange(code, size, 0x1800u, 0x26e0u) == kHavenNativeHashPlanet)
            flags |= kHavenNativePlanet;
        if (havenNativeHashRange(code, size, 0x1800u, 0x2818u) == 0xd1c992ceb16d2c73ull)
            flags |= kHavenNativeC6;
        if (havenNativeHashRange(code, size, 0x1800u, 0x1df8u) == 0x4db59c0004b3b7a9ull)
            flags |= kHavenNativeC8;
        if (havenNativeHashRange(code, size, 0x1800u, 0x2920u) == 0xa9edd3e21d820f49ull)
            flags |= kHavenNativeE6;
        if (havenNativeHashRange(code, size, 0x1990u, 0x1c00u) == 0x11977c7b7c5df622ull)
            flags |= kHavenNativeTT;
        if (havenNativeHashRange(code, size, 0x2bb8u, 0x30b8u) == 0x350d9a27c12a6e6aull)
            flags |= kHavenNativeTTBig;
        if (havenNativeHashRange(code, size, 0x1988u, 0x1c00u) == 0x2539776c554deb51ull)
            flags |= kHavenNativePoint;
        if (havenNativeHashRange(code, size, 0x1800u, 0x1e40u) == 0xa48242d53dd52cedull)
        {
            flags |= kHavenNativeN1;
            if (havenNativeHashRange(code, size, 0x1e40u, 0x22d0u) == 0x3e58f17d3e817d85ull)
                flags |= kHavenNativeN1Skin;
        }
        if (havenNativeHashRange(code, size, 0x1810u, 0x1820u) == 0x8d229f28ffd468d4ull &&
            havenNativeHashRange(code, size, 0x2930u, 0x2e28u) == 0xe45dad9d60f1d6b2ull)
            flags |= kHavenNativeE6Skin;
        if (havenNativeHashRange(code, size, 0x0060u, 0x0070u) == 0x8dc259290061e3adull &&
            havenNativeHashRange(code, size, 0x12f8u, 0x13e8u) == 0x6c904e8347a6b685ull)
            flags |= kHavenNativeMorph0060;
        if (havenNativeHashRange(code, size, 0x0050u, 0x0060u) == 0x8d6a9f29001501a0ull &&
            havenNativeHashRange(code, size, 0x1210u, 0x12f0u) == 0xc4908d807b37e22cull)
            flags |= kHavenNativeSetup0050;
        if (havenNativeHashRange(code, size, 0x1e00u, 0x2120u) == 0x33aab4dcb57bc5a7ull)
            flags |= kHavenNativeMain1820;
        if (havenNativeHashRange(code, size, 0x2120u, 0x2370u) == 0x4431c932cd3632b4ull)
            flags |= kHavenNativeMain1830;
        if (havenNativeHashRange(code, size, 0x1850u, 0x1a08u) == 0x8be01e8c2a16f161ull)
            flags |= kHavenNativeE6A9;
        if (havenNativeHashRange(code, size, 0x1db8u, 0x2cb8u) == 0x81d79e8c73206261ull)
            flags |= kHavenNativeShadowVol;
        if (havenNativeHashRange(code, size, 0x0000u, 0x1ef8u) == 0x1ca25e2ecbf8815dull &&
            havenNativeHashRange(code, size, 0x2138u, 0x2300u) == 0x99d454b628b9900cull)
            flags |= kHavenNativeTerrain; // 000002ff082972f9 terrain (whole program)
        return flags;
    }

    inline bool havenNativeOn()
    {
        static const bool on = []()
        {
            const char *v = std::getenv("PS2X_VU1_NATIVE");
            return !(v && v[0] == '0');
        }();
        return on;
    }

    // SSE helpers matching VU1 float semantics (denormals flushed, Inf/NaN clamped to +-FLT_MAX).
    inline __m128 havenSseNorm(__m128 v)
    {
        const __m128i b = _mm_castps_si128(v);
        const __m128i e = _mm_and_si128(b, _mm_set1_epi32(0x7F800000));
        const __m128i sign = _mm_and_si128(b, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i isZero = _mm_cmpeq_epi32(e, _mm_setzero_si128());
        const __m128i isInf = _mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000));
        __m128i r = _mm_andnot_si128(_mm_or_si128(isZero, isInf), b);
        r = _mm_or_si128(r, _mm_and_si128(sign, isZero));
        r = _mm_or_si128(r, _mm_and_si128(_mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)), isInf));
        return _mm_castsi128_ps(r);
    }

    // VU1 FTOI0 on 4 lanes (truncation toward zero, clamping out-of-range floats to INT32_MIN/MAX).
    inline __m128i havenSseFtoi0(__m128 v)
    {
        // Fast path: if all lanes are strictly within [-2147483520.0f, 2147483520.0f] (fits in int32),
        // _mm_cvttps_epi32 is exact. Otherwise clamp lane-by-lane like havenFloatToInt.
        const __m128 lim = _mm_set1_ps(2147483520.0f);
        const __m128 absV = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
        if (_mm_movemask_ps(_mm_cmplt_ps(absV, lim)) == 0xF)
            return _mm_cvttps_epi32(v);
        alignas(16) float f[4];
        alignas(16) int32_t o[4];
        _mm_store_ps(f, v);
        for (int i = 0; i < 4; ++i)
            o[i] = havenFloatToInt(f[i], 1.0f);
        return _mm_load_si128(reinterpret_cast<const __m128i *>(o));
    }

    // VU1 1.0f / denom (matches VU1 DIV Q, vf0w, vfX).
    inline float havenVu1Recip(float d)
    {
        d = havenNorm(d);
        if (d == 0.0f)
            return std::signbit(d) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
        return havenNorm(1.0f / d);
    }

    // VU1 1.0f / sqrt(x*x + y*y + z*z) (matches VU1 ERLENG / RSQRT).
    inline float havenVu1Rlen3(const float *v)
    {
        const float x = havenNorm(v[0]), y = havenNorm(v[1]), z = havenNorm(v[2]);
        const float s = havenNorm(havenNorm(havenNorm(x * x) + havenNorm(y * y)) + havenNorm(z * z));
        if (s <= 0.0f)
            return std::numeric_limits<float>::max();
        return havenNorm(1.0f / std::sqrt(s));
    }

    // Matrix-vector multiply matching VU1 order:
    //   ACC = r3 * v.w; ACC += r0 * v.x; ACC += r1 * v.y; out = ACC + r2 * v.z
    // (or specific orders where noted).
    inline __m128 havenMatMulRow4(__m128 m0, __m128 m1, __m128 m2, __m128 m3, __m128 v)
    {
        __m128 acc = havenSseNorm(_mm_mul_ps(m0, _mm_shuffle_ps(v, v, 0x00)));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m1, _mm_shuffle_ps(v, v, 0x55)))));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m2, _mm_shuffle_ps(v, v, 0xAA)))));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m3, _mm_shuffle_ps(v, v, 0xFF)))));
        return acc;
    }

    // Transform 3D position p by (vf1, vf2, vf3, vf4) in the exact order used by 01e021bf81e703bc:
    //   ACC = vf4; ACC += vf2 * p.y; ACC += vf3 * p.z; out = ACC + vf1 * p.x
    inline __m128 havenTransformPos_4231(__m128 m1, __m128 m2, __m128 m3, __m128 m4, __m128 p)
    {
        __m128 acc = m4;
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m2, _mm_shuffle_ps(p, p, 0x55)))));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m3, _mm_shuffle_ps(p, p, 0xAA)))));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m1, _mm_shuffle_ps(p, p, 0x00)))));
        return acc;
    }

    // Transform 3D position p in the order used by the clipping path's viewport transform:
    //   ACC = vf1 * p.x; ACC += vf2 * p.y; ACC += vf3 * p.z; out = ACC + vf4
    inline __m128 havenTransformPos_1234(__m128 m1, __m128 m2, __m128 m3, __m128 m4, __m128 p)
    {
        __m128 acc = havenSseNorm(_mm_mul_ps(m1, _mm_shuffle_ps(p, p, 0x00)));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m2, _mm_shuffle_ps(p, p, 0x55)))));
        acc = havenSseNorm(_mm_add_ps(acc, havenSseNorm(_mm_mul_ps(m3, _mm_shuffle_ps(p, p, 0xAA)))));
        acc = havenSseNorm(_mm_add_ps(acc, m4));
        return acc;
    }

    // VU1 CLIPw.xyz c, c -> 6-bit clip mask
    inline uint32_t havenClipFlags(__m128 c)
    {
        alignas(16) float v[4];
        _mm_store_ps(v, c);
        const float w = std::fabs(havenNorm(v[3]));
        const float x = havenNorm(v[0]), y = havenNorm(v[1]), z = havenNorm(v[2]);
        uint32_t m = 0u;
        if (x >  w) m |= 0x01u;
        if (x < -w) m |= 0x02u;
        if (y >  w) m |= 0x04u;
        if (y < -w) m |= 0x08u;
        if (z >  w) m |= 0x10u;
        if (z < -w) m |= 0x20u;
        return m;
    }

    inline const uint8_t *havenVuQPtr(const uint8_t *vuData, uint32_t dataSize, uint32_t q)
    {
        return vuData + ((q * 16u) & (dataSize - 1u));
    }

    inline uint8_t *havenVuQPtrMut(uint8_t *vuData, uint32_t dataSize, uint32_t q)
    {
        return vuData + ((q * 16u) & (dataSize - 1u));
    }

    // Submit a completed GIF packet buffer (same sink as VU1Interpreter::finishXgkick).
    inline void havenNativeSubmitGif(GS &gs, PS2Memory *memory, const uint8_t *pkt, uint32_t bytes)
    {
        if (memory)
        {
            const auto t0 = std::chrono::steady_clock::now();
            memory->submitGifPacket(GifPathId::Path1, pkt, bytes);
            havenGifTime().ns += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
            havenGifTime().bytes += bytes;
        }
        else
        {
            gs.processGIFPacket(pkt, bytes);
        }
    }

    // -------------------------------------------------------------------------
    // Shared VU1 Matrix & Lighting Setup: 0x0000 (no clip) and 0x0010 (with clip)
    // -------------------------------------------------------------------------
    bool havenNativeRunSetup(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, bool withClip)
    {
        VU1State &s = HV(m_state);
        auto loadQ = [&](uint32_t q) -> __m128
        {
            return havenSseNorm(_mm_loadu_ps(reinterpret_cast<const float *>(havenVuQPtr(vuData, dataSize, q))));
        };

        __m128 w0 = loadQ(0), w1 = loadQ(1), w2 = loadQ(2), w3 = loadQ(3);
        const __m128 vp0 = loadQ(4), vp1 = loadQ(5), vp2 = loadQ(6), vp3 = loadQ(7);

        _mm_storeu_ps(s.vf[1], havenMatMulRow4(vp0, vp1, vp2, vp3, w0));
        _mm_storeu_ps(s.vf[2], havenMatMulRow4(vp0, vp1, vp2, vp3, w1));
        _mm_storeu_ps(s.vf[3], havenMatMulRow4(vp0, vp1, vp2, vp3, w2));
        _mm_storeu_ps(s.vf[4], havenMatMulRow4(vp0, vp1, vp2, vp3, w3));
        _mm_storeu_ps(s.vf[5], w0);
        _mm_storeu_ps(s.vf[6], w1);
        _mm_storeu_ps(s.vf[7], w2);
        _mm_storeu_ps(s.vf[8], w3);

        if (withClip)
        {
            const __m128 c0 = loadQ(8), c1 = loadQ(9), c2 = loadQ(10), c3 = loadQ(11);
            _mm_storeu_ps(s.vf[18], havenMatMulRow4(c0, c1, c2, c3, w0));
            _mm_storeu_ps(s.vf[19], havenMatMulRow4(c0, c1, c2, c3, w1));
            _mm_storeu_ps(s.vf[20], havenMatMulRow4(c0, c1, c2, c3, w2));
            _mm_storeu_ps(s.vf[21], havenMatMulRow4(c0, c1, c2, c3, w3));
            _mm_storeu_ps(s.vf[9],  c0);
            _mm_storeu_ps(s.vf[10], c1);
            _mm_storeu_ps(s.vf[11], c2);
            _mm_storeu_ps(s.vf[12], c3);
        }
        else
        {
            _mm_storeu_ps(s.vf[9],  vp0);
            _mm_storeu_ps(s.vf[10], vp1);
            _mm_storeu_ps(s.vf[11], vp2);
            _mm_storeu_ps(s.vf[12], vp3);
        }

        uint32_t q23x = 0u;
        std::memcpy(&q23x, havenVuQPtr(vuData, dataSize, 23), 4);
        const int16_t flags = static_cast<int16_t>(q23x & 0xFFFFu);
        s.vi[11] = flags;

        const bool light1 = (flags & 1) != 0;
        const bool light4 = !light1 && ((flags & 4) != 0);
        if (light1 || light4)
        {
            const float inv5 = havenVu1Rlen3(s.vf[5]);
            const float inv6 = havenVu1Rlen3(s.vf[6]);
            const float inv7 = havenVu1Rlen3(s.vf[7]);
            s.vf[5][3] = inv5;
            s.vf[7][3] = inv7;
            for (int c = 0; c < 3; ++c)
            {
                s.vf[5][c] = havenNorm(s.vf[5][c] * inv5);
                s.vf[6][c] = havenNorm(s.vf[6][c] * inv6);
                s.vf[7][c] = havenNorm(s.vf[7][c] * inv7);
            }
            const __m128 l0 = loadQ(12), l1 = loadQ(13), l2 = loadQ(14);
            // Only .xyz are loaded/written for vf13..vf15 and vf24..vf26
            alignas(16) float fl0[4], fl1[4], fl2[4];
            _mm_store_ps(fl0, l0); _mm_store_ps(fl1, l1); _mm_store_ps(fl2, l2);
            for (int c = 0; c < 3; ++c)
            {
                s.vf[13][c] = fl0[c];
                s.vf[14][c] = fl1[c];
                s.vf[15][c] = fl2[c];
                s.vf[24][c] = havenNorm(havenNorm(havenNorm(fl0[c] * s.vf[5][0]) + havenNorm(fl1[c] * s.vf[5][1])) + havenNorm(fl2[c] * s.vf[5][2]));
                s.vf[25][c] = havenNorm(havenNorm(havenNorm(fl0[c] * s.vf[6][0]) + havenNorm(fl1[c] * s.vf[6][1])) + havenNorm(fl2[c] * s.vf[6][2]));
                s.vf[26][c] = havenNorm(havenNorm(havenNorm(fl0[c] * s.vf[7][0]) + havenNorm(fl1[c] * s.vf[7][1])) + havenNorm(fl2[c] * s.vf[7][2]));
            }
            if (light1)
            {
                std::memcpy(s.vf[27], havenVuQPtr(vuData, dataSize, 15), 12); s.vf[27][3] = 0.0f;
                std::memcpy(s.vf[28], havenVuQPtr(vuData, dataSize, 16), 12); s.vf[28][3] = 0.0f;
                std::memcpy(s.vf[29], havenVuQPtr(vuData, dataSize, 17), 12); s.vf[29][3] = 0.0f;
                std::memcpy(s.vf[23], havenVuQPtr(vuData, dataSize, 18), 16);
            }
            else
            {
                std::memcpy(s.vf[27], havenVuQPtr(vuData, dataSize, 15), 12);
            }
        }

        // Trailing MULx.xyz vf15, vf30, vf18x (or MULw.xyz vf15, vf30, vf30w in withClip && light1)
        const float sc = (withClip && light1) ? havenNorm(s.vf[30][3]) : havenNorm(s.vf[18][0]);
        for (int c = 0; c < 3; ++c)
            s.vf[15][c] = havenNorm(havenNorm(s.vf[30][c]) * sc);

        s.vi[12] = withClip ? 1 : 0;
        if (!withClip)
            s.pc = light1 ? 0x0238u : (light4 ? 0x0338u : 0x0360u);
        else
            s.pc = light1 ? 0x05b0u : (light4 ? 0x06b0u : 0x06d8u);
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Shared Sutherland-Hodgman 3D Frustum Clipper (0x06e8..0x1168)
    // Clips triangle (v0, v1, v2) against -Z, -X, +X, +Y, -Y (max 7 vertices)
    // and emits a TRIANGLE_FAN packet using q86 as the GIFtag template.
    // -------------------------------------------------------------------------
    struct HavenClipVert
    {
        __m128 vp;   // viewport-space (h.x, h.y, h.z, h.w)
        __m128 uv;   // (s, t, 1.0f, 0.0f)
        __m128 rgba; // float(r, g, b, a)
        __m128 clip; // clip-space (c.x, c.y, c.z, c.w)
    };

    inline bool havenClipPlaneOutside(__m128 c, int plane)
    {
        const uint32_t f = havenClipFlags(c);
        switch (plane)
        {
        case 0: return (f & 0x20u) != 0u; // -Z
        case 1: return (f & 0x02u) != 0u; // -X
        case 2: return (f & 0x01u) != 0u; // +X
        case 3: return (f & 0x04u) != 0u; // +Y
        default: return (f & 0x08u) != 0u; // -Y
        }
    }

    inline HavenClipVert havenClipIntersect(const HavenClipVert &a, const HavenClipVert &b, int plane)
    {
        alignas(16) float ac[4], bc[4];
        _mm_store_ps(ac, a.clip);
        _mm_store_ps(bc, b.clip);
        float num = 0.0f, den = 1.0f;
        switch (plane)
        {
        case 0: // -Z: 0x0ba0
            den = havenNorm(havenNorm(bc[2] - ac[2]) + havenNorm(bc[3] - ac[3]));
            num = havenNorm(havenNorm(0.0f - ac[2]) - ac[3]);
            break;
        case 1: // -X: 0x0c88
            den = havenNorm(havenNorm(bc[0] - ac[0]) + havenNorm(bc[3] - ac[3]));
            num = havenNorm(havenNorm(0.0f - ac[0]) - ac[3]);
            break;
        case 2: // +X: 0x0d00
            den = havenNorm(havenNorm(havenNorm(bc[3] - ac[3]) - bc[0]) + ac[0]);
            num = havenNorm(ac[0] - ac[3]);
            break;
        case 3: // +Y: 0x0d80
            den = havenNorm(havenNorm(havenNorm(bc[3] - ac[3]) - bc[1]) + ac[1]);
            num = havenNorm(ac[1] - ac[3]);
            break;
        default: // -Y: 0x0e00
            den = havenNorm(havenNorm(bc[1] - ac[1]) + havenNorm(bc[3] - ac[3]));
            num = havenNorm(havenNorm(0.0f - ac[1]) - ac[3]);
            break;
        }
        float t = havenNorm(num * havenVu1Recip(den));
        if (t > 1.0f) t = 1.0f;
        if (t < 0.0f) t = 0.0f;
        const __m128 tv = _mm_set1_ps(t);
        HavenClipVert r;
        r.vp   = havenSseNorm(_mm_add_ps(havenSseNorm(_mm_mul_ps(havenSseNorm(_mm_sub_ps(b.vp,   a.vp)),   tv)), a.vp));
        r.uv   = havenSseNorm(_mm_add_ps(havenSseNorm(_mm_mul_ps(havenSseNorm(_mm_sub_ps(b.uv,   a.uv)),   tv)), a.uv));
        r.rgba = havenSseNorm(_mm_add_ps(havenSseNorm(_mm_mul_ps(havenSseNorm(_mm_sub_ps(b.rgba, a.rgba)), tv)), a.rgba));
        r.clip = havenSseNorm(_mm_add_ps(havenSseNorm(_mm_mul_ps(havenSseNorm(_mm_sub_ps(b.clip, a.clip)), tv)), a.clip));
        return r;
    }

    inline int havenClipPolygon5Planes(HavenClipVert *poly, uint32_t triClipBits)
    {
        // Which of the 5 planes have at least one vertex outside?
        const bool needPlane[5] = {
            (triClipBits & 0x20820u) != 0u, // -Z
            (triClipBits & 0x02082u) != 0u, // -X
            (triClipBits & 0x01041u) != 0u, // +X
            (triClipBits & 0x04104u) != 0u, // +Y
            (triClipBits & 0x08208u) != 0u, // -Y
        };
        HavenClipVert buf[2][8];
        int src = 0, n = 3;
        buf[0][0] = poly[0];
        buf[0][1] = poly[1];
        buf[0][2] = poly[2];
        bool planeActive = false; // note: VU1 accumulates vi2 |= vi1 across planes!
        for (int p = 0; p < 5; ++p)
        {
            if (needPlane[p])
                planeActive = true;
            if (!planeActive)
                continue;
            const int dst = src ^ 1;
            int outN = 0;
            const bool out0 = havenClipPlaneOutside(buf[src][0].clip, p);
            if (!out0 && outN <= 6)
                buf[dst][outN++] = buf[src][0];
            bool prevOut = out0;
            for (int i = 1; i < n; ++i)
            {
                const bool curOut = havenClipPlaneOutside(buf[src][i].clip, p);
                if (curOut != prevOut && outN <= 6)
                    buf[dst][outN++] = havenClipIntersect(buf[src][i - 1], buf[src][i], p);
                if (!curOut && outN <= 6)
                    buf[dst][outN++] = buf[src][i];
                prevOut = curOut;
            }
            // Closing edge (n - 1) -> 0
            if (out0 != prevOut && outN <= 6)
                buf[dst][outN++] = havenClipIntersect(buf[src][n - 1], buf[src][0], p);
            src = dst;
            n = outN;
            if (n < 3)
                return 0;
        }
        for (int i = 0; i < n; ++i)
            poly[i] = buf[src][i];
        return n;
    }

    // -------------------------------------------------------------------------
    // Native Renderer #1: 01e021bf81e703bc (Main World Renderer, entry 0x1800)
    // Handles both unclipped (vi12 == 0) and clipped (vi12 != 0) triangle strips.
    // -------------------------------------------------------------------------
    bool havenNativeRunMainWorld(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize,
                                 GS &gs, PS2Memory *memory)
    {
        VU1State &s = HV(m_state);
        const uint32_t base = s.top & 0x3FFu;
        const uint8_t *hdrPtr = havenVuQPtr(vuData, dataSize, base + 2u);
        uint32_t hdrWords[4];
        std::memcpy(hdrWords, hdrPtr, 16);
        const uint32_t cnt = hdrWords[0] & 0xFFFFu;
        if (cnt < 9u || (cnt % 3u) != 0u || cnt > 204u)
            return false;
        const uint32_t nVerts = cnt / 3u;

        // Verify GIFtag at base + 210 is the expected packed ST/RGBAQ/XYZ2 strip.
        uint64_t tagLo = 0, tagHi = 0;
        std::memcpy(&tagLo, havenVuQPtr(vuData, dataSize, base + 210u), 8);
        std::memcpy(&tagHi, havenVuQPtr(vuData, dataSize, base + 210u) + 8, 8);
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const bool eop = ((tagLo >> 15) & 1u) != 0u;
        const bool pre = ((tagLo >> 46) & 1u) != 0u;
        const uint32_t primReg = static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
        const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
        const uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (!eop || flg != 0u || nreg != 3u || tagHi != 0x512ull || nloop != nVerts)
            return false;

        // Direct native GS bypass: emit compact HavenNativePacketHeader + HavenNativeVertex[]
        // into the ordered GifArbiter stream when running in the game (memory != nullptr).
        // When memory == nullptr (e.g. vubench) or PS2X_NATIVE_GS=0, emit exact GIF packets.
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();

        // Offset subtracted from every vertex position: hdrWords[1..3] (q[base+2].yzw)
        float offArr[4];
        std::memcpy(&offArr[0], &hdrWords[1], 4);
        std::memcpy(&offArr[1], &hdrWords[2], 4);
        std::memcpy(&offArr[2], &hdrWords[3], 4);
        offArr[3] = 0.0f;
        const __m128 offset = havenSseNorm(_mm_loadu_ps(offArr));
        const __m128 m1 = havenSseNorm(_mm_loadu_ps(s.vf[1]));
        const __m128 m2 = havenSseNorm(_mm_loadu_ps(s.vf[2]));
        const __m128 m3 = havenSseNorm(_mm_loadu_ps(s.vf[3]));
        const __m128 m4 = havenSseNorm(_mm_loadu_ps(s.vf[4]));
        const __m128 uvScale = _mm_set1_ps(1.0f / 4096.0f);

        auto packNativeVert = [](HavenNativeVertex &nv, const float stq[4], const uint32_t col[4],
                                 const uint32_t xyz[4], uint32_t posW)
        {
            nv.x = static_cast<float>(static_cast<uint16_t>(xyz[0] & 0xFFFFu)) * (1.0f / 16.0f);
            nv.y = static_cast<float>(static_cast<uint16_t>(xyz[1] & 0xFFFFu)) * (1.0f / 16.0f);
            nv.z = static_cast<double>(static_cast<float>(xyz[2]));
            nv.s = stq[0];
            nv.t = stq[1];
            nv.q = stq[2];
            nv.rgba = (col[0] & 0xFFu) | ((col[1] & 0xFFu) << 8) | ((col[2] & 0xFFu) << 16) | ((col[3] & 0xFFu) << 24);
            nv.u = 0u;
            nv.v = 0u;
            nv.fog = 0u;
            nv.adc = static_cast<uint8_t>((posW >> 15) & 1u);
            nv.pad = 0u;
        };

        // Output buffers (stack-allocated, max 68 vertices per strip)
        alignas(16) uint8_t pkt[(1u + 68u * 3u) * 16u];
        alignas(16) uint8_t natPkt[sizeof(HavenNativePacketHeader) + 68u * sizeof(HavenNativeVertex)];
        HavenNativeVertex *natVerts = reinterpret_cast<HavenNativeVertex *>(natPkt + sizeof(HavenNativePacketHeader));
        if (directGs)
        {
            HavenNativePacketHeader hdr{};
            hdr.magic0 = kHavenNativeMagic0;
            hdr.magic1 = kHavenNativeMagic1;
            hdr.primReg = primReg;
            hdr.vertexCount = static_cast<uint16_t>(nVerts);
            hdr.pre = pre ? 1u : 0u;
            hdr.flags = 0u;
            std::memcpy(natPkt, &hdr, sizeof(hdr));
        }
        else
        {
            std::memcpy(pkt, &tagLo, 8);
            std::memcpy(pkt + 8, &tagHi, 8);
        }

        if (s.vi[12] == 0)
        {
            // Fast non-clipping path (0x18c0..0x1a10)
            for (uint32_t k = 0; k < nVerts; ++k)
            {
                const uint32_t qIn = base + 3u + 3u * k;
                const uint8_t *pPos = havenVuQPtr(vuData, dataSize, qIn + 0u);
                const uint8_t *pUv  = havenVuQPtr(vuData, dataSize, qIn + 1u);
                const uint8_t *pCol = havenVuQPtr(vuData, dataSize, qIn + 2u);

                const __m128 rawPos = havenSseNorm(_mm_loadu_ps(reinterpret_cast<const float *>(pPos)));
                const __m128 pos = havenSseNorm(_mm_sub_ps(rawPos, offset));
                const __m128 h = havenTransformPos_4231(m1, m2, m3, m4, pos);
                const float qVal = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(h, h, 0xFF)));
                const __m128 qVec = _mm_set1_ps(qVal);

                // UV: ITOF12.xy (int32 -> float / 4096.0f), z = 1.0f, multiply xyz by Q
                const __m128i uvI = _mm_loadu_si128(reinterpret_cast<const __m128i *>(pUv));
                __m128 stq = _mm_mul_ps(_mm_cvtepi32_ps(uvI), uvScale);
                stq = _mm_mul_ps(havenSseNorm(stq), qVec);
                alignas(16) float stqOut[4];
                _mm_store_ps(stqOut, havenSseNorm(stq));
                stqOut[2] = qVal;
                stqOut[3] = 0.0f;

                // XYZ2: FTOI0(h.xyz * Q), w = input pos.w verbatim (contains ADC bit 15)
                const __m128 hq = havenSseNorm(_mm_mul_ps(h, qVec));
                const __m128i xyzI = havenSseFtoi0(hq);
                uint32_t posW = 0u;
                std::memcpy(&posW, pPos + 12, 4);

                if (directGs)
                {
                    alignas(16) uint32_t xyzArr[4], colArr[4];
                    _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
                    std::memcpy(colArr, pCol, 16);
                    packNativeVert(natVerts[k], stqOut, colArr, xyzArr, posW);
                }
                else
                {
                    uint8_t *dst = pkt + (1u + 3u * k) * 16u;
                    std::memcpy(dst + 0, stqOut, 16);
                    std::memcpy(dst + 16, pCol, 16);
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 32), xyzI);
                    std::memcpy(dst + 44, &posW, 4);
                }
            }

            if (directGs)
            {
                const uint32_t natBytes = static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + nVerts * sizeof(HavenNativeVertex));
                havenNativeSubmitGif(gs, memory, natPkt, natBytes);
            }
            else
            {
                const uint32_t pktBytes = (1u + 3u * nVerts) * 16u;
                havenNativeSubmitGif(gs, memory, pkt, pktBytes);
            }
            s.pc = 0x1a20u;
            s.ebit = true;
            return true;
        }

        // Clipping path (vi12 != 0, 0x1a20..0x1dd8 + shared clipper 0x06e8..0x1208)
        // Safety check: first two vertices of a strip should have ADC bit 0 set so we don't depend on
        // stale q24/q25/clip history from before this run.
        for (uint32_t k = 0; k < 2u; ++k)
        {
            uint32_t w0 = 0u;
            std::memcpy(&w0, havenVuQPtr(vuData, dataSize, base + 3u + 3u * k) + 12, 4);
            if ((w0 & 1u) == 0u)
                return false;
        }

        const __m128 c1 = havenSseNorm(_mm_loadu_ps(s.vf[18]));
        const __m128 c2 = havenSseNorm(_mm_loadu_ps(s.vf[19]));
        const __m128 c3 = havenSseNorm(_mm_loadu_ps(s.vf[20]));
        const __m128 c4 = havenSseNorm(_mm_loadu_ps(s.vf[21]));

        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        const bool clipDirect = directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);

        __m128 histClip[3]{};
        __m128 histVp[3]{};
        __m128 histUv[3]{};
        uint32_t histCol[3][4]{};
        uint32_t clipReg = s.clip;

        for (uint32_t k = 0; k < nVerts; ++k)
        {
            const uint32_t qIn = base + 3u + 3u * k;
            const uint8_t *pPos = havenVuQPtr(vuData, dataSize, qIn + 0u);
            const uint8_t *pUv  = havenVuQPtr(vuData, dataSize, qIn + 1u);
            const uint8_t *pCol = havenVuQPtr(vuData, dataSize, qIn + 2u);

            const __m128 rawPos = havenSseNorm(_mm_loadu_ps(reinterpret_cast<const float *>(pPos)));
            const __m128 pos = havenSseNorm(_mm_sub_ps(rawPos, offset));
            const __m128 cPos = havenTransformPos_4231(c1, c2, c3, c4, pos);
            const __m128 hPos = havenTransformPos_1234(m1, m2, m3, m4, pos);
            const __m128 hPosClip = havenTransformPos_4231(m1, m2, m3, m4, pos);

            const __m128i uvI = _mm_loadu_si128(reinterpret_cast<const __m128i *>(pUv));
            alignas(16) float uvF[4];
            _mm_store_ps(uvF, havenSseNorm(_mm_mul_ps(_mm_cvtepi32_ps(uvI), uvScale)));
            uvF[2] = 1.0f;
            uvF[3] = 0.0f;
            const __m128 uvVec = _mm_load_ps(uvF);

            uint32_t posW = 0u;
            std::memcpy(&posW, pPos + 12, 4);
            uint32_t adc = posW & 1u;

            // Shift rolling 3-vertex history and CLIP register
            histClip[0] = histClip[1]; histClip[1] = histClip[2]; histClip[2] = cPos;
            histVp[0]   = histVp[1];   histVp[1]   = histVp[2];   histVp[2]   = hPosClip;
            histUv[0]   = histUv[1];   histUv[1]   = histUv[2];   histUv[2]   = uvVec;
            std::memcpy(histCol[0], histCol[1], 16);
            std::memcpy(histCol[1], histCol[2], 16);
            std::memcpy(histCol[2], pCol, 16);

            const uint32_t cFlags = havenClipFlags(cPos);
            clipReg = ((clipReg << 6) | cFlags) & 0xFFFFFFu;

            if (adc == 0u)
            {
                const uint32_t triBits = clipReg & 0x3FFFFu;
                if (triBits != 0u)
                {
                    adc = 1u; // Suppress unclipped strip triangle; either culled or emitted via clipped fan
                    const uint32_t c0b = (triBits >> 12) & 0x3Fu;
                    const uint32_t c1b = (triBits >> 6)  & 0x3Fu;
                    const uint32_t c2b = (triBits >> 0)  & 0x3Fu;
                    const bool culled = (c0b & c1b & c2b) != 0u;
                    if (!culled)
                    {
                        HavenClipVert poly[8];
                        for (int j = 0; j < 3; ++j)
                        {
                            poly[j].vp = histVp[j];
                            poly[j].uv = histUv[j];
                            const __m128i ci = _mm_loadu_si128(reinterpret_cast<const __m128i *>(histCol[j]));
                            poly[j].rgba = havenSseNorm(_mm_cvtepi32_ps(ci));
                            poly[j].clip = histClip[j];
                        }
                        const int nPoly = havenClipPolygon5Planes(poly, triBits);
                        if (nPoly >= 3)
                        {
                            // Emit clipped TRIANGLE_FAN packet (matching q86 template + nPoly | 0x8000)
                            alignas(16) uint8_t fanPkt[(1u + 8u * 3u) * 16u];
                            alignas(16) uint8_t natFanPkt[sizeof(HavenNativePacketHeader) + 8u * sizeof(HavenNativeVertex)];
                            HavenNativeVertex *natFanVerts = reinterpret_cast<HavenNativeVertex *>(natFanPkt + sizeof(HavenNativePacketHeader));
                            if (clipDirect)
                            {
                                HavenNativePacketHeader fhdr{};
                                fhdr.magic0 = kHavenNativeMagic0;
                                fhdr.magic1 = kHavenNativeMagic1;
                                fhdr.primReg = static_cast<uint32_t>((clipTagLo >> 47) & 0x7FFu);
                                fhdr.vertexCount = static_cast<uint16_t>(nPoly);
                                fhdr.pre = ((clipTagLo >> 46) & 1u) ? 1u : 0u;
                                fhdr.flags = 0u;
                                std::memcpy(natFanPkt, &fhdr, sizeof(fhdr));
                            }
                            else
                            {
                                const uint64_t fanLo = (clipTagLo & ~0xFFFFull) | static_cast<uint64_t>(nPoly | 0x8000u);
                                std::memcpy(fanPkt, &fanLo, 8);
                                std::memcpy(fanPkt + 8, &clipTagHi, 8);
                            }
                            for (int j = 0; j < nPoly; ++j)
                            {
                                const float qv = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(poly[j].vp, poly[j].vp, 0xFF)));
                                const __m128 qVec = _mm_set1_ps(qv);
                                alignas(16) float stqOut[4];
                                _mm_store_ps(stqOut, havenSseNorm(_mm_mul_ps(poly[j].uv, qVec)));
                                stqOut[2] = qv;
                                stqOut[3] = 0.0f;

                                __m128 hq = havenSseNorm(_mm_mul_ps(poly[j].vp, qVec));
                                // 0x09f0 / 0x0a50: MAXz.z vf9, vf9, vf0z (clamp Z >= 0)
                                alignas(16) float hqF[4];
                                _mm_store_ps(hqF, hq);
                                if (hqF[2] < 0.0f) hqF[2] = 0.0f;
                                const __m128i xyzI = havenSseFtoi0(_mm_load_ps(hqF));
                                const __m128i colI = havenSseFtoi0(poly[j].rgba);

                                if (clipDirect)
                                {
                                    alignas(16) uint32_t xyzArr[4], colArr[4];
                                    _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
                                    _mm_store_si128(reinterpret_cast<__m128i *>(colArr), colI);
                                    packNativeVert(natFanVerts[j], stqOut, colArr, xyzArr, 0u);
                                }
                                else
                                {
                                    uint8_t *fd = fanPkt + (1u + 3u * static_cast<uint32_t>(j)) * 16u;
                                    std::memcpy(fd + 0, stqOut, 16);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(fd + 16), colI);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(fd + 32), xyzI);
                                    const uint32_t zW = 0u;
                                    std::memcpy(fd + 44, &zW, 4);
                                }
                            }
                            if (clipDirect)
                                havenNativeSubmitGif(gs, memory, natFanPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + static_cast<uint32_t>(nPoly) * sizeof(HavenNativeVertex)));
                            else
                                havenNativeSubmitGif(gs, memory, fanPkt, (1u + 3u * static_cast<uint32_t>(nPoly)) * 16u);
                        }
                    }
                }
            }

            // Write strip vertex k
            const float qVal = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(hPos, hPos, 0xFF)));
            const __m128 qVec = _mm_set1_ps(qVal);
            alignas(16) float stqOut[4];
            _mm_store_ps(stqOut, havenSseNorm(_mm_mul_ps(uvVec, qVec)));
            stqOut[2] = qVal;
            stqOut[3] = 0.0f;

            const __m128 hq = havenSseNorm(_mm_mul_ps(hPos, qVec));
            const __m128i xyzI = havenSseFtoi0(hq);
            const uint32_t outW = adc ? 0xFFFFu : 0u; // ISUB vi8, vi0, vi8 -> 0 or 0xFFFF

            if (directGs)
            {
                alignas(16) uint32_t xyzArr[4], colArr[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
                std::memcpy(colArr, pCol, 16);
                packNativeVert(natVerts[k], stqOut, colArr, xyzArr, outW);
            }
            else
            {
                uint8_t *dst = pkt + (1u + 3u * k) * 16u;
                std::memcpy(dst + 0, stqOut, 16);
                std::memcpy(dst + 16, pCol, 16);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 32), xyzI);
                std::memcpy(dst + 44, &outW, 4);
            }
        }

        // Keep clip history in q24..q26 and s.clip consistent for any subsequent emulated run
        _mm_storeu_ps(reinterpret_cast<float *>(havenVuQPtrMut(vuData, dataSize, 24u)), histClip[0]);
        _mm_storeu_ps(reinterpret_cast<float *>(havenVuQPtrMut(vuData, dataSize, 25u)), histClip[1]);
        _mm_storeu_ps(reinterpret_cast<float *>(havenVuQPtrMut(vuData, dataSize, 26u)), histClip[2]);
        s.clip = clipReg;

        if (directGs)
        {
            const uint32_t natBytes = static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + nVerts * sizeof(HavenNativeVertex));
            havenNativeSubmitGif(gs, memory, natPkt, natBytes);
        }
        else
        {
            const uint32_t pktBytes = (1u + 3u * nVerts) * 16u;
            havenNativeSubmitGif(gs, memory, pkt, pktBytes);
        }
        s.pc = 0x1c80u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native Renderer #2: 01fff93c81e703bc (lit / skinned renderer)
    //   0x1800 -> 0x1850: static lit strips (0x1850..0x19d8, unclipped vi12 == 0 only)
    //   0x1810 -> 0x1de8: 1-3 bone skinned lit strips with vertex cache (0x1de8..0x2218,
    //                     MSCNT resumes 0x20b8 / 0x2210, unclipped vi12 == 0 only)
    // Clipped runs (vi12 != 0) fall back to the emulated VU1 path.
    // Every FMAC op below is the emulator's value path (operands normalized, a*b and acc + a*b in
    // float under the VU rounding mode, result normalized, written only to its dest lanes), so the
    // output is bit-identical to the emulated program.
    // -------------------------------------------------------------------------
    struct HavenLitOps
    {
        static __m128 N(__m128 v) { return havenSseNorm(v); }
        static __m128 sub(__m128 a, __m128 b) { return N(_mm_sub_ps(N(a), N(b))); }
        static __m128 splat(__m128 v, int lane)
        {
            switch (lane)
            {
            case 0: return _mm_shuffle_ps(v, v, 0x00);
            case 1: return _mm_shuffle_ps(v, v, 0x55);
            case 2: return _mm_shuffle_ps(v, v, 0xAA);
            default: return _mm_shuffle_ps(v, v, 0xFF);
            }
        }
        // dest mask in VU order (x = 8, y = 4, z = 2, w = 1)
        static __m128 sel(__m128 oldV, __m128 newV, uint32_t dest)
        {
            const __m128 m = _mm_castsi128_ps(_mm_set_epi32((dest & 1u) ? -1 : 0, (dest & 2u) ? -1 : 0, (dest & 4u) ? -1 : 0, (dest & 8u) ? -1 : 0));
            return _mm_or_ps(_mm_and_ps(m, newV), _mm_andnot_ps(m, oldV));
        }
        static __m128 mul(__m128 a, __m128 b) { return N(_mm_mul_ps(N(a), N(b))); }
        static __m128 madd(__m128 acc, __m128 a, __m128 b) { return N(_mm_add_ps(N(acc), _mm_mul_ps(N(a), N(b)))); }
        static __m128 add(__m128 a, __m128 b) { return N(_mm_add_ps(N(a), N(b))); }
        static __m128 maxs(__m128 a, float b)
        {
            alignas(16) float v[4];
            _mm_store_ps(v, N(a));
            const float bc = havenNorm(b);
            for (int c = 0; c < 4; ++c) v[c] = v[c] > bc ? v[c] : bc;
            return _mm_load_ps(v);
        }
        static __m128 mins(__m128 a, float b)
        {
            alignas(16) float v[4];
            _mm_store_ps(v, N(a));
            const float bc = havenNorm(b);
            for (int c = 0; c < 4; ++c) v[c] = v[c] < bc ? v[c] : bc;
            return _mm_load_ps(v);
        }
        static __m128 minv(__m128 a, __m128 b)
        {
            alignas(16) float va[4], vb[4];
            _mm_store_ps(va, N(a));
            _mm_store_ps(vb, N(b));
            for (int c = 0; c < 4; ++c) va[c] = va[c] < vb[c] ? va[c] : vb[c];
            return _mm_load_ps(va);
        }
        static __m128 mr32(__m128 v)
        {
            return _mm_shuffle_ps(v, v, 0x39); // (y, z, w, x)
        }
        static __m128 itof(__m128 raw, float scale)
        {
            return _mm_div_ps(_mm_cvtepi32_ps(_mm_castps_si128(raw)), _mm_set1_ps(scale));
        }
        static __m128 itof0(__m128 raw) { return _mm_cvtepi32_ps(_mm_castps_si128(raw)); }
        static __m128 ftoi(__m128 v, float scale)
        {
            alignas(16) float f[4];
            alignas(16) int32_t o[4];
            _mm_store_ps(f, N(v));
            for (int c = 0; c < 4; ++c) o[c] = havenFloatToInt(f[c], scale);
            return _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i *>(o)));
        }
        static float lane(__m128 v, int l)
        {
            alignas(16) float f[4];
            _mm_store_ps(f, v);
            return f[l];
        }
        static uint32_t bits(__m128 v, int l)
        {
            alignas(16) uint32_t u[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(u), _mm_castps_si128(v));
            return u[l];
        }
    };

    inline __m128 havenLd(const uint8_t *vuData, uint32_t dataSize, uint32_t q)
    {
        return _mm_loadu_ps(reinterpret_cast<const float *>(havenVuQPtr(vuData, dataSize, q)));
    }
    inline __m128 havenReg(const VU1State &s, int r) { return _mm_loadu_ps(s.vf[r]); }

    inline void havenPackNativeVert(HavenNativeVertex &nv, const uint8_t *stq, const uint8_t *rgba, const uint8_t *xyz)
    {
        float st[3];
        uint32_t col[4], p[4];
        std::memcpy(st, stq, 12);
        std::memcpy(col, rgba, 16);
        std::memcpy(p, xyz, 16);
        nv.x = static_cast<float>(static_cast<uint16_t>(p[0] & 0xFFFFu)) * (1.0f / 16.0f);
        nv.y = static_cast<float>(static_cast<uint16_t>(p[1] & 0xFFFFu)) * (1.0f / 16.0f);
        nv.z = static_cast<double>(static_cast<float>(p[2]));
        nv.s = st[0];
        nv.t = st[1];
        nv.q = st[2];
        nv.rgba = (col[0] & 0xFFu) | ((col[1] & 0xFFu) << 8) | ((col[2] & 0xFFu) << 16) | ((col[3] & 0xFFu) << 24);
        nv.u = 0u;
        nv.v = 0u;
        nv.fog = 0u;
        nv.adc = static_cast<uint8_t>((p[3] >> 15) & 1u);
        nv.pad = 0u;
    }

    // Is the GIFtag at q a packed ST/RGBAQ/XYZ2 strip tag (nloop == n, EOP) that the direct path can draw?
    inline bool havenLitTagOk(const uint8_t *vuData, uint32_t dataSize, uint32_t q, uint32_t n, uint64_t &tagLo)
    {
        uint64_t tagHi = 0;
        std::memcpy(&tagLo, havenVuQPtr(vuData, dataSize, q), 8);
        std::memcpy(&tagHi, havenVuQPtr(vuData, dataSize, q) + 8, 8);
        return (tagLo & 0x7FFFu) == n && ((tagLo >> 15) & 1u) != 0u && ((tagLo >> 58) & 3u) == 0u &&
               ((tagLo >> 60) & 0xFu) == 3u && tagHi == 0x512ull;
    }

    // Kick qwords [first, first + 1 + 3n) (tag + n vertices) the way XGKICK would, or as one native strip.
    inline void havenLitKick(GS &gs, PS2Memory *memory, const uint8_t *vuData, uint32_t dataSize, uint32_t first, uint32_t n,
                             bool directGs, uint64_t tagLo)
    {
        if (directGs)
        {
            alignas(16) uint8_t natPkt[sizeof(HavenNativePacketHeader) + 70u * sizeof(HavenNativeVertex)];
            HavenNativePacketHeader hdr{};
            hdr.magic0 = kHavenNativeMagic0;
            hdr.magic1 = kHavenNativeMagic1;
            hdr.primReg = static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
            hdr.vertexCount = static_cast<uint16_t>(n);
            hdr.pre = ((tagLo >> 46) & 1u) ? 1u : 0u;
            hdr.flags = 0u;
            std::memcpy(natPkt, &hdr, sizeof(hdr));
            HavenNativeVertex *nv = reinterpret_cast<HavenNativeVertex *>(natPkt + sizeof(HavenNativePacketHeader));
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint32_t q = first + 1u + 3u * k;
                havenPackNativeVert(nv[k], havenVuQPtr(vuData, dataSize, q), havenVuQPtr(vuData, dataSize, q + 1u),
                                    havenVuQPtr(vuData, dataSize, q + 2u));
            }
            havenNativeSubmitGif(gs, memory, natPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + n * sizeof(HavenNativeVertex)));
        }
        else
            havenNativeSubmitGif(gs, memory, havenVuQPtr(vuData, dataSize, first), (1u + 3u * n) * 16u);
    }

    inline void havenStoreXyz(uint8_t *vuData, uint32_t dataSize, uint32_t q, __m128 v)
    {
        std::memcpy(havenVuQPtrMut(vuData, dataSize, q), &v, 12); // SQ.xyz
    }
    inline void havenStoreXyzw(uint8_t *vuData, uint32_t dataSize, uint32_t q, __m128 v)
    {
        std::memcpy(havenVuQPtrMut(vuData, dataSize, q), &v, 16);
    }
    inline void havenStoreW(uint8_t *vuData, uint32_t dataSize, uint32_t q, int32_t vi) // ISW.w
    {
        const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(vi & 0xFFFF));
        std::memcpy(havenVuQPtrMut(vuData, dataSize, q) + 12, &val, 4);
    }

    // Static lit strip, entry 0x1800 (B 0x1850), vi12 == 0.
    bool havenNativeRunLitStatic(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        if (s.vi[12] != 0)
            return false;
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0 || count / 3 > 69)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 212u + 3u * n > 1024u || top + 3u + 3u * n + 3u > 1024u)
            return false; // would wrap: leave it to the emulator
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;

        // 1858..1880: vf5 = q19, copy the tag (210 -> 211), I = 255
        const __m128 vf5 = havenLd(vuData, dataSize, 19u);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);
        s.i = 255.0f;
        const float iReg = 255.0f;
        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf23 = havenReg(s, 23), vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26);
        const __m128 vf27 = havenReg(s, 27), vf28 = havenReg(s, 28), vf29 = havenReg(s, 29);
        __m128 acc = _mm_loadu_ps(s.acc);
        __m128 vf9 = _mm_setzero_ps();
        vf9 = O::sel(vf9, _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f), 0xFu); // MOVE.xyzw vf9, vf0
        __m128 vf6 = _mm_setzero_ps(), vf7 = _mm_setzero_ps(), vf8 = _mm_setzero_ps(), vf12 = _mm_setzero_ps(), vf31 = _mm_setzero_ps();
        float q = s.q;
        int32_t vi8 = s.vi[8];
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 3u * k;
            const uint32_t qout = top + 212u + 3u * k;
            vf6 = havenLd(vuData, dataSize, qin);
            const __m128 uvRaw = havenLd(vuData, dataSize, qin + 1u);
            vf31 = havenLd(vuData, dataSize, qin + 2u);
            // transform: ACC = vf4 * 1; ACC += vf2 * y; ACC += vf3 * z; vf7 = ACC + vf1 * x
            acc = O::mul(vf4, one);
            acc = O::madd(acc, vf2, O::splat(O::N(vf6), 1));
            acc = O::madd(acc, vf3, O::splat(O::N(vf6), 2));
            vf7 = O::madd(acc, vf1, O::splat(O::N(vf6), 0));
            vf8 = O::itof(uvRaw, 4096.0f); // ITOF12.xyzw
            // normal: ACC.xyz = vf24 * pos.w; += vf25 * vf8z; vf9.xyz = ACC + vf26 * vf8w
            acc = O::sel(acc, O::mul(vf24, O::splat(O::N(vf6), 3)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
            vf9 = O::sel(vf9, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xEu);
            vf31 = O::itof0(vf31); // ITOF0.xyzw
            q = havenVu1Recip(O::lane(vf7, 3)); // DIV Q, vf0w, vf7w
            vf9 = O::sel(vf9, O::maxs(vf9, 0.0f), 0xEu); // MAXx.xyz vf9, vf9, vf0x
            vi8 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu); // MTIR vi8, vf6w
            vf8 = O::sel(vf8, one, 0x2u);                          // MR32.z vf8, vf0 (vf0.w = 1)
            vf9 = O::sel(vf9, vf31, 0x1u);                         // MOVE.w vf9, vf31
            // light: ACC = vf23 * 1; += vf27 * vf9x; += vf28 * vf9y; vf9.xyz = ACC + vf29 * vf9z
            acc = O::sel(acc, O::mul(vf23, one), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf27, O::splat(O::N(vf9), 0)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf28, O::splat(O::N(vf9), 1)), 0xEu);
            vf9 = O::sel(vf9, O::madd(acc, vf29, O::splat(O::N(vf9), 2)), 0xEu);
            vi8 = (vi8 & 1);
            vi8 = static_cast<int16_t>(0 - vi8);
            havenStoreW(vuData, dataSize, qout + 2u, vi8); // ISW.w vi8, 2(vi15)
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf7 = O::mul(vf7, qv);                       // MULq.xyzw vf7
            vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);   // MULq.xyz vf8
            acc = O::sel(acc, O::mul(vf31, one), 0xEu); // MULAw.xyz ACC, vf31, vf0w
            vf9 = O::sel(vf9, O::madd(acc, vf5, vf9), 0xEu); // MADD.xyz vf9, vf5, vf9
            vf7 = O::ftoi(vf7, 1.0f);                    // FTOI0.xyzw vf7
            vf9 = O::sel(vf9, O::mins(vf9, iReg), 0xEu); // MINIi.xyz vf9, vf9, I
            havenStoreXyz(vuData, dataSize, qout + 2u, vf7);
            havenStoreXyz(vuData, dataSize, qout + 0u, vf8);
            vf12 = O::ftoi(vf9, 1.0f); // FTOI0.xyzw vf12, vf9
            havenStoreXyzw(vuData, dataSize, qout + 1u, vf12);
        }
        havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);

        // registers as the program leaves them (those later code can read)
        _mm_storeu_ps(s.vf[5], vf5);
        _mm_storeu_ps(s.vf[7], vf7);
        _mm_storeu_ps(s.vf[12], vf12);
        _mm_storeu_ps(s.vf[31], vf31);
        s.q = q;
        s.vi[2] = static_cast<int16_t>(top + 3u + 3u * n);
        s.vi[3] = s.vi[2];
        s.vi[4] = 1;
        s.vi[8] = vi8;
        s.vi[13] = static_cast<int32_t>(top);
        s.vi[14] = static_cast<int32_t>(top + 211u);
        s.vi[15] = static_cast<int32_t>(top + 212u + 3u * n);
        s.pc = 0x19e0u;
        s.ebit = true;
        return true;
    }

    // Skinned lit strip: entry 0x1810 (B 0x1de8) or MSCNT resume 0x20b8 / 0x2210 (B 0x1e30), vi12 == 0.
    bool havenNativeRunLitSkinned(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, bool entry)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        // vi12 != 0: clip-space check only (0x1f78 / 0x20f8): a vertex whose last three CLIP results have any bit
        // set gets ADC, the strip is not cut against the frustum.
        const bool clipped = s.vi[12] != 0;
        if (!entry && s.vi[11] != 0)
            return false; // first vertex would take the cache path into an empty batch
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 4) != 0 || count / 4 > 52)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 4);
        if (top + 211u + 3u * n > 1024u || top + 3u + 4u * n + 7u > 1024u)
            return false;
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;

        const __m128 one = _mm_set1_ps(1.0f);
        __m128 acc = _mm_loadu_ps(s.acc);
        if (entry)
        {
            // 1de8..1e20
            const __m128 q19 = havenLd(vuData, dataSize, 19u);
            const __m128 q20 = havenLd(vuData, dataSize, 20u);
            _mm_storeu_ps(s.vf[22], O::sel(havenReg(s, 22), q20, 0xCu)); // LQ.xy vf22
            s.i = 255.0f;
            _mm_storeu_ps(s.vf[9], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
            _mm_storeu_ps(s.vf[17], O::mul(havenReg(s, 27), q19));
            _mm_storeu_ps(s.vf[30], O::mul(havenReg(s, 28), q19));
            _mm_storeu_ps(s.vf[31], O::mul(havenReg(s, 29), q19));
            _mm_storeu_ps(s.vf[5], O::sel(q19, O::mul(q19, havenReg(s, 23)), 0xEu));
            s.vi[6] = 7;
            s.vi[9] = 255;
            s.vi[10] = 0;
            s.vi[11] = 0;
        }
        const float iReg = havenNorm(s.i);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf5 = havenReg(s, 5), vf17 = havenReg(s, 17), vf30 = havenReg(s, 30), vf31 = havenReg(s, 31);
        const __m128 vf22 = havenReg(s, 22), vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26);
        const int32_t vi6 = s.vi[6];
        int32_t vi10 = s.vi[10];
        int32_t vi11 = s.vi[11];
        int32_t vi8 = s.vi[8];
        float q = s.q;
        __m128 vf8 = havenReg(s, 8), vf9 = havenReg(s, 9), vf14 = havenReg(s, 14), vf15 = havenReg(s, 15), vf16 = havenReg(s, 16);
        __m128 vf10 = havenReg(s, 10), vf11 = havenReg(s, 11), vf12 = havenReg(s, 12);
        const uint32_t vi14 = top + 210u;
        bool lastCached = false;
        const __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        uint32_t clipReg = s.clip & 0xFFFFFFu;
        int32_t vi4 = s.vi[4];
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 4u * k;
            const uint32_t qout = vi14 + 1u + 3u * k;
            const __m128 vf6 = havenLd(vuData, dataSize, qin);
            __m128 vf7 = havenLd(vuData, dataSize, qin + 1u);
            const __m128 vf13 = havenLd(vuData, dataSize, qin + 2u);
            if (vi11 != 0)
            {
                // 0x20c8: vertex cache - copy output vertex (vi11 - 1) of this batch
                const uint32_t src = vi14 + 3u * static_cast<uint32_t>((vi11 - 1) & 0xFFFF);
                if (clipped)
                {
                    // 0x20f8: the cached vertex's clip-space position (stored over its input position)
                    const __m128 c = havenLd(vuData, dataSize, top + 3u + 4u * static_cast<uint32_t>((vi11 - 1) & 0xFFFF));
                    clipReg = ((clipReg << 6) | havenClipFlags(c)) & 0xFFFFFFu;
                    if ((clipReg & 0x3FFFFu) != 0u)
                        vi10 = 1;
                }
                vf8 = havenLd(vuData, dataSize, src + 1u);
                vf9 = havenLd(vuData, dataSize, src + 2u);
                vf10 = havenLd(vuData, dataSize, src + 3u);
                vi8 = static_cast<int16_t>(O::bits(vf7, 3) & 0xFFFFu);
                vi8 = vi6 & vi8;
                vi8 = static_cast<int16_t>(0 - vi8);
                vi8 = static_cast<int16_t>(vi8 - vi10);
                vi10 = 0;
                havenStoreXyzw(vuData, dataSize, qout + 0u, vf8);
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf9);
                havenStoreXyz(vuData, dataSize, qout + 2u, vf10);
                havenStoreW(vuData, dataSize, qout + 2u, vi8);
                lastCached = true;
            }
            else
            {
                // 0x1e70: weights, bone count, bone 0
                vf16 = O::ftoi(vf13, 32768.0f);        // FTOI15.xyzw
                int32_t vi9 = static_cast<int16_t>(O::bits(vf7, 1) & 0xFFFFu) & vi6;
                int32_t bone = static_cast<int16_t>(O::bits(vf13, 0) & 0xFFFFu) & vi6;
                vf16 = O::itof(vf16, 32768.0f);         // ITOF15.xyzw
                __m128 vf9b = havenLd(vuData, dataSize, 24u + bone);
                vf10 = havenLd(vuData, dataSize, 32u + bone);
                vf11 = havenLd(vuData, dataSize, 40u + bone);
                vf12 = havenLd(vuData, dataSize, 48u + bone);
                vf8 = O::sel(vf8, O::mul(vf6, O::splat(O::N(vf16), 0)), 0xEu);
                acc = O::sel(acc, O::mul(vf9b, O::splat(O::N(vf6), 3)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf7), 2)), 0xEu);
                vf14 = O::sel(vf14, O::madd(acc, vf11, O::splat(O::N(vf7), 3)), 0xEu);
                acc = O::sel(acc, O::mul(vf12, O::splat(O::N(vf16), 0)), 0xEu);
                vi9 = static_cast<int16_t>(vi9 - 1);
                const int32_t bone1 = static_cast<int16_t>(O::bits(vf13, 1) & 0xFFFFu) & vi6;
                const int32_t bone2 = static_cast<int16_t>(O::bits(vf13, 2) & 0xFFFFu) & vi6;
                acc = O::sel(acc, O::madd(acc, vf9b, O::splat(O::N(vf8), 0)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf8), 1)), 0xEu);
                vf15 = O::sel(vf15, O::madd(acc, vf11, O::splat(O::N(vf8), 2)), 0xEu);
                // normal into light space
                acc = O::sel(acc, O::mul(vf24, O::splat(O::N(vf14), 0)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf14), 1)), 0xEu);
                vf14 = O::sel(vf14, O::madd(acc, vf26, O::splat(O::N(vf14), 2)), 0xEu);
                vf9b = havenLd(vuData, dataSize, 24u + bone1);
                vf10 = havenLd(vuData, dataSize, 32u + bone1);
                vf12 = havenLd(vuData, dataSize, 48u + bone1);
                vf11 = havenLd(vuData, dataSize, 40u + bone1); // delay slot of the IBEQ: loaded either way
                if (vi9 != 0)
                {
                    // bone 1 (0x1f08)
                    vf8 = O::sel(vf8, O::mul(vf6, O::splat(O::N(vf16), 1)), 0xEu);
                    vi9 = static_cast<int16_t>(vi9 - 1);
                    acc = O::sel(acc, O::mul(vf12, O::splat(O::N(vf16), 1)), 0xEu);
                    acc = O::sel(acc, O::madd(acc, vf15, one), 0xEu);
                    vf12 = havenLd(vuData, dataSize, 48u + bone2);
                    acc = O::sel(acc, O::madd(acc, vf9b, O::splat(O::N(vf8), 0)), 0xEu);
                    acc = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf8), 1)), 0xEu);
                    vf15 = O::sel(vf15, O::madd(acc, vf11, O::splat(O::N(vf8), 2)), 0xEu);
                    vf9b = havenLd(vuData, dataSize, 24u + bone2); // delay slot
                    if (vi9 != 0)
                    {
                        // bone 2 (0x1f38)
                        vf8 = O::sel(vf8, O::mul(vf6, O::splat(O::N(vf16), 2)), 0xEu);
                        vf10 = havenLd(vuData, dataSize, 32u + bone2);
                        acc = O::sel(acc, O::mul(vf12, O::splat(O::N(vf16), 2)), 0xEu);
                        vf11 = havenLd(vuData, dataSize, 40u + bone2);
                        acc = O::sel(acc, O::madd(acc, vf15, one), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf9b, O::splat(O::N(vf8), 0)), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf8), 1)), 0xEu);
                        vf15 = O::sel(vf15, O::madd(acc, vf11, O::splat(O::N(vf8), 2)), 0xEu);
                    }
                }
                // 0x1f68
                vf7 = O::sel(vf7, O::add(vf7, vf22), 0xCu);            // ADD.xy vf7, vf7, vf22
                vf9 = O::sel(vf9b, O::maxs(vf14, 0.0f), 0xEu);         // MAXx.xyz vf9, vf14, vf0x (vf9.w from the last LQ)
                vi8 = static_cast<int16_t>(O::bits(vf7, 3) & 0xFFFFu);  // MTIR vi8, vf7w
                if (clipped)
                {
                    // 0x1f78: clip-space position, CLIP, stored over the input position for the vertex cache
                    acc = O::mul(vf18, O::splat(O::N(vf15), 0));
                    vi4 = static_cast<int16_t>(vi4 - 1);
                    acc = O::madd(acc, vf19, O::splat(O::N(vf15), 1));
                    acc = O::madd(acc, vf20, O::splat(O::N(vf15), 2));
                    vf8 = O::madd(acc, vf21, one);
                    clipReg = ((clipReg << 6) | havenClipFlags(vf8)) & 0xFFFFFFu;
                    havenStoreXyzw(vuData, dataSize, qin, vf8);
                    if ((clipReg & 0x3FFFFu) != 0u)
                        vi10 = 1;
                }
                // 0x1ff0: transform
                acc = O::mul(vf4, one);
                vi8 = vi6 & vi8;
                vf7 = O::sel(vf7, one, 0x2u); // MR32.z vf7, vf0
                acc = O::madd(acc, vf2, O::splat(O::N(vf15), 1));
                acc = O::madd(acc, vf3, O::splat(O::N(vf15), 2));
                vf8 = O::madd(acc, vf1, O::splat(O::N(vf15), 0));
                vi8 = static_cast<int16_t>(0 - vi8);
                vi8 = static_cast<int16_t>(vi8 - vi10);
                // light colour
                acc = O::sel(acc, O::mul(vf17, O::splat(O::N(vf9), 0)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf30, O::splat(O::N(vf9), 1)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf31, O::splat(O::N(vf9), 2)), 0xEu);
                vf9 = O::sel(vf9, vf5, 0x1u);                           // MOVE.w vf9, vf5
                vf9 = O::sel(vf9, O::madd(acc, vf5, one), 0xEu);        // MADDw.xyz vf9, vf5, vf0w
                q = havenVu1Recip(O::lane(vf8, 3));                     // DIV Q, vf0w, vf8w
                vi10 = 0;
                havenStoreW(vuData, dataSize, qout + 2u, vi8);          // ISW.w vi8, 2(vi15)
                vf9 = O::sel(vf9, O::mins(vf9, iReg), 0xEu);            // MINIi.xyz
                const __m128 qv = _mm_set1_ps(havenNorm(q));
                vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);               // MULq.xyz vf8
                vf9 = O::ftoi(vf9, 1.0f);                                // FTOI0.xyzw vf9
                vf15 = O::sel(vf15, O::mul(vf7, qv), 0xEu);             // MULq.xyz vf15, vf7
                vf8 = O::sel(vf8, O::ftoi(vf8, 1.0f), 0xEu);            // FTOI0.xyz vf8
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf9);
                havenStoreXyz(vuData, dataSize, qout + 0u, vf15);
                havenStoreXyz(vuData, dataSize, qout + 2u, vf8);
                lastCached = false;
            }
            // next vertex's cache index: MTIR vi11, vf6w (next) & 255
            vi11 = static_cast<int16_t>(O::bits(havenLd(vuData, dataSize, qin + 4u), 3) & 0xFFFFu) & 255;
        }
        havenLitKick(gs, memory, vuData, dataSize, vi14, n, directGs, tagLo);

        _mm_storeu_ps(s.vf[8], vf8);
        _mm_storeu_ps(s.vf[9], vf9);
        _mm_storeu_ps(s.vf[10], vf10);
        _mm_storeu_ps(s.vf[11], vf11);
        _mm_storeu_ps(s.vf[12], vf12);
        _mm_storeu_ps(s.vf[14], vf14);
        _mm_storeu_ps(s.vf[15], vf15);
        _mm_storeu_ps(s.vf[16], vf16);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[2] = static_cast<int16_t>(top + 3u + 4u * n);
        s.vi[3] = s.vi[2];
        s.vi[8] = vi8;
        s.vi[9] = 255;
        s.vi[10] = vi10;
        s.vi[4] = vi4;
        s.clip = clipReg;
        s.vi[11] = 0; // delay slot of the XGKICK [E]
        s.vi[13] = static_cast<int32_t>(top);
        s.vi[14] = static_cast<int32_t>(vi14);
        s.vi[15] = static_cast<int32_t>(vi14 + 1u + 3u * n);
        s.pc = lastCached ? 0x2210u : 0x20b8u;
        s.ebit = true;
        return true;
    }

    // Emit a clipped polygon as the fan the local clippers build at q87 (tag from q86, NLOOP = n | EOP).
    // zMin: MINI.z of the projected Z with this value (01c6), applied after the optional MAXz.z clamp.
    inline void havenEmitClipFan(GS &gs, PS2Memory *memory, const uint8_t *vuData, uint32_t dataSize,
                                 const HavenClipVert *poly, int nPoly, bool clipDirect, bool clampZ0, bool useZMax, float zMax)
    {
        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        alignas(16) uint8_t fanPkt[(1u + 8u * 3u) * 16u];
        alignas(16) uint8_t natFanPkt[sizeof(HavenNativePacketHeader) + 8u * sizeof(HavenNativeVertex)];
        HavenNativeVertex *natFanVerts = reinterpret_cast<HavenNativeVertex *>(natFanPkt + sizeof(HavenNativePacketHeader));
        if (clipDirect)
        {
            HavenNativePacketHeader fhdr{};
            fhdr.magic0 = kHavenNativeMagic0;
            fhdr.magic1 = kHavenNativeMagic1;
            fhdr.primReg = static_cast<uint32_t>((clipTagLo >> 47) & 0x7FFu);
            fhdr.vertexCount = static_cast<uint16_t>(nPoly);
            fhdr.pre = ((clipTagLo >> 46) & 1u) ? 1u : 0u;
            fhdr.flags = 0u;
            std::memcpy(natFanPkt, &fhdr, sizeof(fhdr));
        }
        else
        {
            const uint64_t fanLo = (clipTagLo & ~0xFFFFull) | static_cast<uint64_t>(nPoly | 0x8000u);
            std::memcpy(fanPkt, &fanLo, 8);
            std::memcpy(fanPkt + 8, &clipTagHi, 8);
        }
        for (int j = 0; j < nPoly; ++j)
        {
            const float qv = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(poly[j].vp, poly[j].vp, 0xFF)));
            const __m128 qVec = _mm_set1_ps(qv);
            alignas(16) float stqOut[4];
            _mm_store_ps(stqOut, havenSseNorm(_mm_mul_ps(havenSseNorm(poly[j].uv), qVec)));
            stqOut[2] = qv;
            stqOut[3] = 0.0f;
            alignas(16) float hqF[4];
            _mm_store_ps(hqF, havenSseNorm(_mm_mul_ps(havenSseNorm(poly[j].vp), qVec)));
            if (clampZ0 && hqF[2] < 0.0f) hqF[2] = 0.0f;
            if (useZMax && !(hqF[2] < zMax)) hqF[2] = zMax;
            const __m128i xyzI = havenSseFtoi0(_mm_load_ps(hqF));
            const __m128i colI = havenSseFtoi0(havenSseNorm(poly[j].rgba));
            alignas(16) uint32_t xyzArr[4], colArr[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
            _mm_store_si128(reinterpret_cast<__m128i *>(colArr), colI);
            if (clipDirect)
            {
                HavenNativeVertex &nv = natFanVerts[j];
                nv.x = static_cast<float>(static_cast<uint16_t>(xyzArr[0] & 0xFFFFu)) * (1.0f / 16.0f);
                nv.y = static_cast<float>(static_cast<uint16_t>(xyzArr[1] & 0xFFFFu)) * (1.0f / 16.0f);
                nv.z = static_cast<double>(static_cast<float>(xyzArr[2]));
                nv.s = stqOut[0];
                nv.t = stqOut[1];
                nv.q = stqOut[2];
                nv.rgba = (colArr[0] & 0xFFu) | ((colArr[1] & 0xFFu) << 8) | ((colArr[2] & 0xFFu) << 16) | ((colArr[3] & 0xFFu) << 24);
                nv.u = 0u; nv.v = 0u; nv.fog = 0u; nv.adc = 0u; nv.pad = 0u;
            }
            else
            {
                uint8_t *fd = fanPkt + (1u + 3u * static_cast<uint32_t>(j)) * 16u;
                std::memcpy(fd + 0, stqOut, 16);
                std::memcpy(fd + 16, colArr, 16);
                xyzArr[3] = 0u;
                std::memcpy(fd + 32, xyzArr, 16);
            }
        }
        if (clipDirect)
            havenNativeSubmitGif(gs, memory, natFanPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + static_cast<uint32_t>(nPoly) * sizeof(HavenNativeVertex)));
        else
            havenNativeSubmitGif(gs, memory, fanPkt, (1u + 3u * static_cast<uint32_t>(nPoly)) * 16u);
    }

    // FCOR trivial reject of the shared routine at 0x30 (0x1170): all three vertices outside one plane.
    inline bool havenClipAllOutside(uint32_t clipReg)
    {
        static const uint32_t kMasks[6] = {0xfdf7dfu, 0xfefbefu, 0xffdf7du, 0xffefbeu, 0xffbefbu, 0xff7df7u};
        for (uint32_t m : kMasks)
            if (((clipReg | m) & 0xFFFFFFu) == 0xFFFFFFu)
                return true;
        return false;
    }

    // -------------------------------------------------------------------------
    // Native planet renderer: 800002ff3f800000, program 0x1800..0x26e0 (recursive sphere patch
    // subdivision). Every VU op is reproduced in program order on a local register file with the
    // same value semantics as the other native renderers (operands normalized, result normalized,
    // written to the dest lanes only). Registers keep their raw VU bits; the n copies are the
    // normalized values the FMAC unit sees. The four cull tests (FMAND with the sign-bit mask)
    // read the MAC flags of the FMAC op issued 4 cycles before: those sign bits are the signs of
    // the op's normalized result lanes. Leaves that need the clipped path (0x2680) are not done
    // natively: the whole run then falls back to the emulator before anything is submitted (VU
    // memory written so far is rewritten identically by the emulated run, and the VU registers
    // are untouched).
    // -------------------------------------------------------------------------
    namespace havenpl
    {
        inline __m128 N(__m128 v) { return havenSseNorm(v); }
        inline __m128 mul(__m128 a, __m128 b) { return havenSseNorm(_mm_mul_ps(a, b)); }
        inline __m128 madd(__m128 c, __m128 a, __m128 b) { return havenSseNorm(_mm_add_ps(c, _mm_mul_ps(a, b))); }
        inline __m128 add(__m128 a, __m128 b) { return havenSseNorm(_mm_add_ps(a, b)); }
        inline __m128 sub(__m128 a, __m128 b) { return havenSseNorm(_mm_sub_ps(a, b)); }
        template <int L> inline __m128 spl(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(L, L, L, L)); }
        // dest mask in VU order (x = 8, y = 4, z = 2, w = 1)
        template <uint32_t D> inline __m128 sel(__m128 o, __m128 n)
        {
            const __m128 m = _mm_castsi128_ps(_mm_set_epi32((D & 1u) ? -1 : 0, (D & 2u) ? -1 : 0, (D & 4u) ? -1 : 0, (D & 8u) ? -1 : 0));
            return _mm_or_ps(_mm_and_ps(m, n), _mm_andnot_ps(m, o));
        }
        // copy raw lane S of src into lane D of o (MOVE / MR32 / LQ with a one-lane dest)
        template <int D, int S> inline __m128 raw(__m128 o, __m128 src)
        {
            return sel<(8u >> D)>(o, _mm_shuffle_ps(src, src, _MM_SHUFFLE(S, S, S, S)));
        }
        inline float lane0(__m128 v) { return _mm_cvtss_f32(v); }
        template <int L> inline float lane(__m128 v) { return _mm_cvtss_f32(spl<L>(v)); }
        // MAC sign bits (x = 0x80, y = 0x40, z = 0x20, w = 0x10) of the dest lanes of a result
        template <uint32_t D> inline int32_t signs(__m128 r)
        {
            const int m = _mm_movemask_ps(r);
            const int32_t f = ((m & 1) << 7) | ((m & 2) << 5) | ((m & 4) << 3) | ((m & 8) << 1);
            return f & static_cast<int32_t>(D << 4);
        }
        inline __m128 ftoi(__m128 vn) { return _mm_castsi128_ps(havenSseFtoi0(vn)); }
    }

    struct HavenPlanetRun
    {
        uint8_t *mem = nullptr;
        uint32_t ds = 0;
        __m128 vf[32];
        __m128 acc;
        float I = 0.0f, Q = 0.0f, P = 0.0f;
        int32_t vi[16];
        // constants for the whole run: raw (register values) and normalized
        __m128 m288[4], m270[4], m274[4], m288n[4], m270n[4], m274n[4];
        __m128 c292n, c300, c300n, c301, c301n, c299, vf21n, one, v0;
        __m128 m1n, m2n, m3n, m4n;
        // last flag-setting FMAC op (for the final MAC / status registers)
        uint8_t lastKind = 0xFFu, lastDest = 0u;
        __m128 lastA, lastB, lastC;
        bool abort = false;
        bool directGs = false;
        bool clipDirect = false;
        uint32_t clip = 0;    // CLIP flag register (clipped leaves only)
        float zMax = 0.0f;    // q299.x (Z clamp of clipped fans)
        uint64_t tagLo = 0;
        GS *gs = nullptr;
        PS2Memory *memory = nullptr;
        uint32_t leaves = 0;
        std::vector<HavenNativeVertex> *verts = nullptr;
        std::vector<uint8_t> *gif = nullptr;
    };

    inline thread_local std::vector<HavenNativeVertex> tHavenPlanetVerts;
    inline thread_local std::vector<uint8_t> tHavenPlanetGif;

    // Exact MAC flags (and status) of one FMAC op, for the final flag registers.
    inline uint32_t havenPlMac(uint8_t kind, uint8_t dest, __m128 a, __m128 b, __m128 c, uint32_t *statusOut, uint32_t *stickyOut)
    {
        alignas(16) float fa[4], fb[4], fc[4], r[4];
        _mm_store_ps(fa, havenSseNorm(a));
        _mm_store_ps(fb, havenSseNorm(b));
        _mm_store_ps(fc, havenSseNorm(c));
        uint32_t mac = 0, status = 0, sticky = 0;
        const bool ps = (kind == kHavenOpMadd || kind == kHavenOpMsub);
        switch (kind)
        {
        case kHavenOpAdd: havenFmacLanes<kHavenOpAdd>(dest, fa, fb, fc, ps, false, r, mac, status, sticky); break;
        case kHavenOpSub: havenFmacLanes<kHavenOpSub>(dest, fa, fb, fc, ps, false, r, mac, status, sticky); break;
        case kHavenOpMul: havenFmacLanes<kHavenOpMul>(dest, fa, fb, fc, ps, false, r, mac, status, sticky); break;
        default: havenFmacLanes<kHavenOpMadd>(dest, fa, fb, fc, ps, false, r, mac, status, sticky); break;
        }
        *statusOut = status;
        *stickyOut = sticky;
        return mac;
    }

    inline void havenPlLast(HavenPlanetRun &r, uint8_t kind, uint8_t dest, __m128 a, __m128 b, __m128 c)
    {
        r.lastKind = kind; r.lastDest = dest; r.lastA = a; r.lastB = b; r.lastC = c;
    }

    // RSQRT Q, vf0w, x (numerator 1.0), as the reference lower-unit op computes it
    inline float havenPlRsqrt(float x)
    {
        const float radicand = havenNorm(x);
        const float den = std::sqrt(std::fabs(radicand));
        const float result = (den != 0.0f) ? 1.0f / den : std::numeric_limits<float>::max();
        return havenNorm(result);
    }
    // ERSQRT P, x
    inline float havenPlErsqrt(float x)
    {
        float result = havenNorm(x);
        if (result >= 0.0f)
        {
            result = std::sqrt(result);
            if (result != 0.0f)
                result = 1.0f / result;
        }
        return havenNorm(result);
    }

    inline int32_t havenPlIlw(const HavenPlanetRun &r, uint32_t q, int comp)
    {
        uint32_t v;
        std::memcpy(&v, havenVuQPtr(r.mem, r.ds, q) + comp * 4, 4);
        return static_cast<int16_t>(v & 0xFFFFu);
    }

    // Leaf at 0x22d0 (unclipped). pn / an: normalized vf5..8 / vf27..30.
    inline void havenPlanetLeaf(HavenPlanetRun &r, __m128 *pn, const __m128 *an, bool head = true)
    {
        using namespace havenpl;
        __m128 *vf = r.vf;
        if (head)
        {
            r.vi[5] = havenPlIlw(r, 299u, 3);
            r.vi[9] = static_cast<int16_t>(r.vi[9] + 1);
        }
        // 2300..2378: corners through vf1..vf4 (ACC = vf4 * 1; += vf1 x; += vf2 y; v = ACC + vf3 z)
        for (int k = 0; k < 4; ++k)
        {
            const __m128 p = pn[k];
            __m128 acc = madd(r.m4n, r.m1n, spl<0>(p));
            acc = madd(acc, r.m2n, spl<1>(p));
            r.acc = acc;
            pn[k] = madd(acc, r.m3n, spl<2>(p));
        }
        vf[17] = r.c301;
        vf[16] = r.c299;
        const uint32_t base = static_cast<uint32_t>(r.vi[2]) & 0xFFFFu;
        const __m128 zmax = spl<0>(N(r.c299));
        const __m128 c20w = ftoi(r.vf21n); // FTOI0 of vf20.w (= vf21.w)
        for (int k = 0; k < 4; ++k)
        {
            __m128 p = pn[k];
            __m128 &a = vf[27 + k];
            r.Q = havenVu1Recip(lane<3>(p));
            const __m128 qv = _mm_set1_ps(r.Q);
            p = mul(p, qv);                                  // MULq.xyzw vfP
            a = sel<0xEu>(a, mul(an[k], qv));                // MULq.xyz vfA
            p = sel<0x2u>(p, _mm_min_ps(p, zmax));           // MINIx.z vfP, vfP, vf16x
            const __m128 accN = sel<0xEu>(r.acc, mul(r.vf21n, spl<3>(an[k]))); // MULAw.xyz ACC, vf21, vfAw
            r.acc = accN;
            const __m128 c20 = madd(accN, r.c301n, r.one);   // MADDw.xyz vf20, vf17, vf0w
            if (k == 3)
                havenPlLast(r, kHavenOpMadd, 0xEu, r.c301n, r.one, accN);
            vf[20] = sel<0xEu>(c20w, ftoi(c20));             // MOVE.w vf20, vf21; FTOI0.xyzw vf20
            p = sel<0x1u>(ftoi(p), _mm_setzero_ps());        // FTOI0.xyzw vfP; MR32.w vfP, vf0
            vf[5 + k] = p;
            havenStoreXyzw(r.mem, r.ds, base + 3u + 3u * k, p);
            havenStoreXyzw(r.mem, r.ds, base + 2u + 3u * k, vf[20]);
            havenStoreXyzw(r.mem, r.ds, base + 1u + 3u * k, a);
        }
        // 2640..2668: XGKICK vi2, then swap 352 <-> 384
        if (r.directGs)
        {
            const size_t at = r.verts->size();
            r.verts->resize(at + 4u);
            for (uint32_t k = 0; k < 4u; ++k)
            {
                const uint32_t q = base + 1u + 3u * k;
                HavenNativeVertex &nv = (*r.verts)[at + k];
                havenPackNativeVert(nv, havenVuQPtr(r.mem, r.ds, q), havenVuQPtr(r.mem, r.ds, q + 1u),
                                    havenVuQPtr(r.mem, r.ds, q + 2u));
                if (k < 2u)
                    nv.adc = 1u; // the quads are joined into one strip: no triangle across two quads
            }
        }
        else
        {
            const size_t at = r.gif->size();
            r.gif->resize(at + 13u * 16u);
            for (uint32_t k = 0; k < 13u; ++k)
                std::memcpy(r.gif->data() + at + k * 16u, havenVuQPtr(r.mem, r.ds, base + k), 16);
        }
        ++r.leaves;
        r.vi[5] = 352;
        r.vi[2] = (r.vi[2] != 352) ? 352 : 384;
    }

    // Submit the buffered leaf strips (keeps the emulator's packet order when a clipped fan follows).
    inline void havenPlanetFlush(HavenPlanetRun &r)
    {
        if (r.directGs)
        {
            const size_t nv = r.verts->size();
            for (size_t at = 0; at < nv; at += 65532u)
            {
                const uint32_t cnt = static_cast<uint32_t>(std::min<size_t>(65532u, nv - at));
                std::vector<uint8_t> &pkt = tHavenPlanetGif;
                pkt.resize(sizeof(HavenNativePacketHeader) + cnt * sizeof(HavenNativeVertex));
                HavenNativePacketHeader hdr{};
                hdr.magic0 = kHavenNativeMagic0;
                hdr.magic1 = kHavenNativeMagic1;
                hdr.primReg = static_cast<uint32_t>((r.tagLo >> 47) & 0x7FFu);
                hdr.vertexCount = static_cast<uint16_t>(cnt);
                hdr.pre = ((r.tagLo >> 46) & 1u) ? 1u : 0u;
                hdr.flags = 0u;
                std::memcpy(pkt.data(), &hdr, sizeof(hdr));
                std::memcpy(pkt.data() + sizeof(hdr), r.verts->data() + at, cnt * sizeof(HavenNativeVertex));
                havenNativeSubmitGif(*r.gs, r.memory, pkt.data(), static_cast<uint32_t>(pkt.size()));
            }
            r.verts->clear();
        }
        else
        {
            for (size_t at = 0; at < r.gif->size(); at += 13u * 16u)
                havenNativeSubmitGif(*r.gs, r.memory, r.gif->data() + at, 13u * 16u);
            r.gif->clear();
        }
    }

    // Clipped leaf 0x2680 (q307.x == 0): clip-space corners through q295..q298, CLIP x4; with no clip bit
    // set the normal leaf (0x2300) runs, else the quad goes as triangles (v7, v6, v5) and (v7, v6, v8)
    // through the local clipper at 0x2d80 (q30..q41: viewport pos, STQ, float colour, clip pos), whose
    // fans clamp Z to [0, q299.x]. The clipper ends by re-CLIPping q25 / q26.
    inline void havenPlanetClippedLeaf(HavenPlanetRun &r, __m128 *pn, const __m128 *an)
    {
        using namespace havenpl;
        __m128 *vf = r.vf;
        r.vi[5] = havenPlIlw(r, 299u, 3);
        r.vi[9] = static_cast<int16_t>(r.vi[9] + 1);
        r.vi[5] = havenPlIlw(r, 307u, 0);
        vf[12] = havenLd(r.mem, r.ds, 298u);
        vf[9] = havenLd(r.mem, r.ds, 295u);
        vf[10] = havenLd(r.mem, r.ds, 296u);
        vf[11] = havenLd(r.mem, r.ds, 297u);
        const __m128 m9 = N(vf[9]), m10 = N(vf[10]), m11 = N(vf[11]), m12 = N(vf[12]);
        auto clipPos = [&](const __m128 p)
        {
            __m128 acc = madd(m12, m9, spl<0>(p));
            acc = madd(acc, m10, spl<1>(p));
            r.acc = acc;
            return madd(acc, m11, spl<2>(p));
        };
        vf[16] = clipPos(pn[3]);
        vf[17] = r.c301;
        vf[13] = clipPos(pn[0]);
        vf[14] = clipPos(pn[1]);
        vf[15] = clipPos(pn[2]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[16])) & 0xFFFFFFu;
        r.clip = ((r.clip << 6) | havenClipFlags(vf[13])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 41u, vf[13]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[14])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 37u, vf[14]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[15])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 33u, vf[15]);
        r.vi[1] = (r.clip & 0xFFFFFFu) != 0u ? 1 : 0;
        if (r.vi[1] == 0)
        {
            havenPlanetLeaf(r, pn, an, false); // 27c8: IBEQ -> 0x2300
            return;
        }
        const __m128 n17 = r.c301n;
        // colour (vf21 * a.w + vf17).xyz, w = vf21.w; viewport position through vf1..vf4
        auto colour = [&](const __m128 a)
        {
            const __m128 accN = sel<0xEu>(r.acc, mul(r.vf21n, spl<3>(a)));
            r.acc = accN;
            return sel<0xEu>(vf[20], madd(accN, n17, r.one));
        };
        auto viewPos = [&](const __m128 p)
        {
            __m128 acc = madd(r.m4n, r.m1n, spl<0>(p));
            acc = madd(acc, r.m2n, spl<1>(p));
            r.acc = acc;
            return madd(acc, r.m3n, spl<2>(p));
        };
        auto clipTri = [&]()
        {
            HavenClipVert poly[8];
            for (int j = 0; j < 3; ++j)
            {
                const uint32_t qo = 30u + 4u * static_cast<uint32_t>(j);
                poly[j].vp = N(havenLd(r.mem, r.ds, qo + 0u));
                poly[j].uv = N(havenLd(r.mem, r.ds, qo + 1u));
                poly[j].rgba = N(havenLd(r.mem, r.ds, qo + 2u));
                poly[j].clip = N(havenLd(r.mem, r.ds, qo + 3u));
            }
            const int nPoly = havenClipPolygon5Planes(poly, r.clip & 0x3FFFFu);
            if (nPoly >= 3)
            {
                havenPlanetFlush(r);
                havenEmitClipFan(*r.gs, r.memory, r.mem, r.ds, poly, nPoly, r.clipDirect, true, true, r.zMax);
            }
            // 0x3150: CLIPw q25, q26
            r.clip = ((r.clip << 6) | havenClipFlags(havenLd(r.mem, r.ds, 25u))) & 0xFFFFFFu;
            r.clip = ((r.clip << 6) | havenClipFlags(havenLd(r.mem, r.ds, 26u))) & 0xFFFFFFu;
        };
        // 27d0..28a0: triangle (v7, v6, v5)
        vf[20] = colour(an[0]);
        vf[20] = raw<3, 3>(vf[20], vf[21]);
        const __m128 p5 = viewPos(pn[0]);
        havenStoreXyzw(r.mem, r.ds, 38u, p5);
        havenStoreXyzw(r.mem, r.ds, 40u, vf[20]);
        havenStoreXyzw(r.mem, r.ds, 39u, vf[27]);
        vf[20] = colour(an[1]);
        vf[20] = raw<3, 3>(vf[20], vf[21]);
        const __m128 p6 = viewPos(pn[1]);
        havenStoreXyzw(r.mem, r.ds, 34u, p6);
        havenStoreXyzw(r.mem, r.ds, 36u, vf[20]);
        havenStoreXyzw(r.mem, r.ds, 35u, vf[28]);
        vf[20] = colour(an[2]);
        vf[20] = raw<3, 3>(vf[20], vf[21]);
        const __m128 p7 = viewPos(pn[2]);
        havenStoreXyzw(r.mem, r.ds, 30u, p7);
        havenStoreXyzw(r.mem, r.ds, 32u, vf[20]);
        havenStoreXyzw(r.mem, r.ds, 31u, vf[29]);
        clipTri();
        // 2b60..2c10: triangle (v7, v6, v8)
        vf[20] = colour(an[3]);
        const __m128 p8 = viewPos(pn[3]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[16])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 40u, vf[20]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[14])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 41u, vf[16]);
        r.clip = ((r.clip << 6) | havenClipFlags(vf[15])) & 0xFFFFFFu;
        havenStoreXyzw(r.mem, r.ds, 39u, vf[30]);
        havenStoreXyzw(r.mem, r.ds, 38u, p8);
        havenStoreXyzw(r.mem, r.ds, 34u, p6);
        vf[20] = colour(an[1]);
        havenStoreXyzw(r.mem, r.ds, 37u, vf[14]);
        havenStoreXyzw(r.mem, r.ds, 35u, vf[28]);
        havenStoreXyzw(r.mem, r.ds, 36u, vf[20]);
        vf[20] = colour(an[2]);
        havenStoreXyzw(r.mem, r.ds, 33u, vf[15]);
        havenStoreXyzw(r.mem, r.ds, 31u, vf[29]);
        havenStoreXyzw(r.mem, r.ds, 30u, p7);
        havenStoreXyzw(r.mem, r.ds, 32u, vf[20]);
        clipTri();
        vf[5] = p5; vf[6] = p6; vf[7] = p7; vf[8] = p8;
    }

    // Subroutine 0x19e0 (one patch): cull, optional lighting, then subdivide or leaf.
    // vf5..8 / vf27..30 hold the patch (raw register values).
    inline void havenPlanetNode(HavenPlanetRun &r)
    {
        using namespace havenpl;
        __m128 *vf = r.vf;
        int32_t *vi = r.vi;
        const __m128 one = r.one, v0 = r.v0, zero = _mm_setzero_ps();
        __m128 pn[4] = {N(vf[5]), N(vf[6]), N(vf[7]), N(vf[8])};
        __m128 an[4] = {N(vf[27]), N(vf[28]), N(vf[29]), N(vf[30])};
        // 19e0..1a00: centre = 0.25 * (vf5 + vf6 + vf7 + vf8)
        r.I = 0.25f;
        __m128 iv = _mm_set1_ps(0.25f);
        __m128 acc = mul(pn[0], iv);
        acc = madd(acc, pn[1], iv);
        acc = madd(acc, pn[2], iv);
        __m128 c13 = madd(acc, pn[3], iv);
        // 1a08..1a40: vf14 = M(288..291) * centre (order w, x, y, z)
        acc = madd(r.m288n[3], r.m288n[0], spl<0>(c13));
        acc = madd(acc, r.m288n[1], spl<1>(c13));
        r.acc = acc;
        __m128 t14 = madd(acc, r.m288n[2], spl<2>(c13));
        const __m128 raw15 = havenLd(r.mem, r.ds, static_cast<uint32_t>(278 + vi[4]));
        const __m128 n15 = N(raw15);
        vf[15] = raw15;
        vf[16] = havenLd(r.mem, r.ds, 292u);
        t14 = sub(t14, n15);
        {
            const __m128 b = spl<0>(r.c292n);
            const __m128 res = sub(t14, b);
            havenPlLast(r, kHavenOpSub, 0x2u, t14, b, zero);
            t14 = sel<0x2u>(t14, res);                        // SUBx.z vf14, vf14, vf16x
            vi[6] = 240;
            vi[5] = signs<0x2u>(res);
        }
        if (vi[5] == 0)
        {
            vf[9] = r.m288[0]; vf[10] = r.m288[1]; vf[11] = r.m288[2]; vf[12] = r.m288[3];
            vf[13] = c13; vf[14] = t14;
            return; // 1a90: IBEQ -> 0x19d0 JR vi14
        }
        // 1aa0..1ad8: vf13 = M(270..273) * centre
        acc = madd(r.m270n[3], r.m270n[0], spl<0>(c13));
        acc = madd(acc, r.m270n[1], spl<1>(c13));
        r.acc = acc;
        c13 = madd(acc, r.m270n[2], spl<2>(c13));
        t14 = sel<0x2u>(t14, sub(c13, one));                  // SUBw.z vf14, vf13, vf0w
        {
            const __m128 res = add(t14, n15);
            havenPlLast(r, kHavenOpAdd, 0x2u, t14, n15, zero);
            t14 = sel<0x2u>(t14, res);                        // ADD.z vf14, vf14, vf15
            vi[6] = 480;
            vi[5] = signs<0x2u>(res);
        }
        if (vi[5] != 0)
        {
            vf[9] = r.m270[0]; vf[10] = r.m270[1]; vf[11] = r.m270[2]; vf[12] = r.m270[3];
            vf[13] = c13; vf[14] = t14;
            return;
        }
        // 1b20..1b58: vf13 = M(274..277) * vf13 (order x, y, z, w)
        acc = mul(r.m274n[0], spl<0>(c13));
        acc = madd(acc, r.m274n[1], spl<1>(c13));
        acc = madd(acc, r.m274n[2], spl<2>(c13));
        r.acc = acc;
        c13 = madd(acc, r.m274n[3], one);
        vf[10] = r.m274[1]; vf[11] = r.m274[2]; vf[12] = r.m274[3];
        vf[13] = c13;
        vf[14] = raw15;                                       // LQ vf14, 278(vi4)
        __m128 res = add(c13, n15);
        vf[9] = res;
        havenPlLast(r, kHavenOpAdd, 0xFu, c13, n15, zero);
        vi[6] = 240;
        vi[5] = signs<0xFu>(res);
        if (vi[5] != 0)
            return;
        res = sub(c13, n15);
        vf[9] = res;
        havenPlLast(r, kHavenOpSub, 0xFu, c13, n15, zero);
        vi[6] = 240;
        vi[5] = signs<0xFu>(res);
        vi[13] = (vi[5] != 0) ? 1 : 0;
        // 1bf0..1c08
        vf[16] = raw<1, 1>(vf[16], havenLd(r.mem, r.ds, 293u)); // LQ.y vf16, 293
        vi[5] = havenPlIlw(r, 299u, 1);
        r.I = 1.0f;
        if (vi[4] == vi[5])
        {
            const __m128 s16y = spl<1>(N(vf[16]));
            if (vi[5] != 0)
            {
                // 1c28..1c50: corner texture coordinates of the top patch
                vf[27] = sel<0xCu>(vf[27], sub(an[0], an[0]));
                vf[28] = sel<0x4u>(vf[28], sub(an[1], an[1]));
                vf[27] = sel<0x2u>(vf[27], one);              // MR32.z vf27, vf0 (vf0.w = 1.0)
                vf[29] = sel<0x8u>(vf[29], sub(an[2], an[2]));
                vf[28] = sel<0x8u>(vf[28], add(v0, s16y));
                vf[29] = sel<0x4u>(vf[29], add(v0, s16y));
                vf[30] = sel<0xCu>(vf[30], add(v0, s16y));
            }
            // 1c58..1c80: transpose the corner positions into vf18 (x), vf19 (y), vf20 (z)
            vf[20] = sel<0x8u>(vf[20], add(v0, spl<2>(pn[0])));
            vf[18] = raw<0, 0>(vf[18], vf[5]);
            vf[20] = sel<0x1u>(vf[20], mul(v0, spl<2>(pn[3])));
            vf[18] = raw<3, 0>(vf[18], vf[8]);
            vf[18] = sel<0x4u>(vf[18], add(v0, spl<0>(pn[1])));
            vf[19] = raw<1, 1>(vf[19], vf[6]);
            vf[18] = sel<0x2u>(vf[18], add(v0, spl<0>(pn[2])));
            vf[19] = raw<0, 1>(vf[19], vf[5]);
            vf[19] = sel<0x2u>(vf[19], add(v0, spl<1>(pn[2])));
            vf[20] = raw<2, 2>(vf[20], vf[7]);
            vf[19] = sel<0x1u>(vf[19], mul(v0, spl<1>(pn[3])));
            vf[20] = raw<1, 2>(vf[20], vf[6]);
            // 1c88..1cd0: per-corner light = clamp(dot(corner, q300), 0, 1) into the .w lanes
            vf[16] = r.c300;
            acc = mul(N(vf[18]), spl<0>(r.c300n));
            acc = madd(acc, N(vf[19]), spl<1>(r.c300n));
            r.acc = acc;
            __m128 l20 = madd(acc, N(vf[20]), spl<2>(r.c300n));
            l20 = _mm_max_ps(l20, zero);                      // MAXx.xyzw vf20, vf20, vf0x
            l20 = _mm_min_ps(l20, one);                       // MINIw.xyzw vf20, vf20, vf0w
            vf[20] = l20;
            vf[27] = sel<0x1u>(vf[27], mul(v0, spl<0>(l20)));
            vf[28] = sel<0x1u>(vf[28], mul(v0, spl<1>(l20)));
            const __m128 b29 = spl<2>(l20);
            vf[29] = sel<0x1u>(vf[29], mul(v0, b29));
            havenPlLast(r, kHavenOpMul, 0x1u, v0, b29, zero);
            vf[30] = raw<3, 3>(vf[30], l20);
            an[0] = N(vf[27]); an[1] = N(vf[28]); an[2] = N(vf[29]); an[3] = N(vf[30]);
        }
        // 1cd8
        if (vi[4] == vi[8])
        {
            if (vi[13] != 0)
            {
                havenPlanetClippedLeaf(r, pn, an);
                return;
            }
            havenPlanetLeaf(r, pn, an);
            return;
        }
        // 1d08..1d70: interpolated light / texture attributes
        iv = _mm_set1_ps(0.5f);
        vf[22] = madd(mul(an[0], iv), an[1], iv);
        vf[23] = madd(mul(an[3], iv), an[1], iv);
        vf[24] = madd(mul(an[2], iv), an[3], iv);
        vf[25] = madd(mul(an[0], iv), an[2], iv);
        iv = _mm_set1_ps(0.25f);
        acc = mul(an[0], iv);
        acc = madd(acc, an[1], iv);
        acc = madd(acc, an[2], iv);
        vf[26] = madd(acc, an[3], iv);
        // 1d78..1de0: edge midpoints and centre
        iv = _mm_set1_ps(0.5f);
        __m128 m9 = madd(mul(pn[0], iv), pn[1], iv);
        __m128 m10 = madd(mul(pn[3], iv), pn[1], iv);
        __m128 m11 = madd(mul(pn[2], iv), pn[3], iv);
        __m128 m12 = madd(mul(pn[0], iv), pn[2], iv);
        iv = _mm_set1_ps(0.25f);
        r.I = 0.25f;
        acc = mul(pn[0], iv);
        acc = madd(acc, pn[1], iv);
        acc = madd(acc, pn[2], iv);
        __m128 m13 = madd(acc, pn[3], iv);
        // 1de8..1e58: squared lengths in .x (ACC = s + s.y; v = ACC + vf31 * s.z)
        const __m128 n31 = N(vf[31]);
        __m128 sq[5];
        const __m128 mids[5] = {m9, m10, m11, m12, m13};
        for (int k = 0; k < 5; ++k)
        {
            const __m128 s = mul(mids[k], mids[k]);
            acc = add(s, spl<1>(s));
            sq[k] = madd(acc, n31, spl<2>(s));
        }
        r.acc = acc;
        // 1e60..1fa8: push the new points onto the unit sphere
        const float q1 = havenPlRsqrt(lane0(sq[0]));
        const float p1 = havenPlErsqrt(lane0(sq[1]));
        m9 = sel<0xEu>(m9, mul(m9, _mm_set1_ps(q1)));
        const float q2 = havenPlRsqrt(lane0(sq[2]));
        const float p2 = havenPlErsqrt(lane0(sq[3]));
        __m128 t = sel<0x8u>(sq[0], _mm_set1_ps(p1));         // MFP.x vf14, P
        m10 = sel<0xEu>(m10, mul(m10, spl<0>(N(t))));
        m11 = sel<0xEu>(m11, mul(m11, _mm_set1_ps(q2)));
        const float q3 = havenPlRsqrt(lane0(sq[4]));
        t = sel<0x8u>(t, _mm_set1_ps(p2));
        m13 = sel<0xEu>(m13, mul(m13, _mm_set1_ps(q3)));
        {
            const __m128 b = spl<0>(N(t));
            havenPlLast(r, kHavenOpMul, 0xEu, m12, b, zero);
            m12 = sel<0xEu>(m12, mul(m12, b));
        }
        vf[9] = m9; vf[10] = m10; vf[11] = m11; vf[12] = m12; vf[13] = m13;
        vf[14] = t; vf[15] = sq[1]; vf[16] = sq[2]; vf[17] = sq[3]; vf[18] = sq[4];
        r.Q = q3;
        r.P = p2;
        // 1fb0..2040: push the 3x3 grid (+ return address) at vi10
        const uint32_t fb = static_cast<uint32_t>(vi[10]) & 0xFFFFu;
        static const uint8_t kPos[9] = {5, 9, 6, 12, 13, 10, 7, 11, 8};
        static const uint8_t kAttr[9] = {27, 22, 28, 25, 26, 23, 29, 24, 30};
        for (uint32_t k = 0; k < 9u; ++k)
            havenStoreXyzw(r.mem, r.ds, fb + k, vf[kPos[k]]);
        {
            const uint32_t v = static_cast<uint32_t>(static_cast<uint16_t>(vi[14] & 0xFFFF));
            std::memcpy(havenVuQPtrMut(r.mem, r.ds, fb + 9u), &v, 4); // ISW.x vi14, 9(vi10)
        }
        for (uint32_t k = 0; k < 9u; ++k)
            havenStoreXyzw(r.mem, r.ds, fb + 10u + k, vf[kAttr[k]]);
        vi[4] = static_cast<int16_t>(vi[4] + 1);
        vi[10] = static_cast<int16_t>(vi[10] + 19);
        // 2058..21f0: four children (grid corners, weight lane of q302+depth, return address)
        static const uint8_t kChild[4][4] = {{0, 1, 3, 4}, {3, 4, 6, 7}, {1, 2, 4, 5}, {4, 5, 7, 8}};
        static const int kLane[4] = {0, 2, 1, 3};
        static const int32_t kRet[4] = {0x20b0 / 8, 0x2118 / 8, 0x2180 / 8, 0x21e8 / 8};
        for (int c = 0; c < 4; ++c)
        {
            const uint32_t f = (static_cast<uint32_t>(vi[10]) & 0xFFFFu) - 19u;
            vi[5] = havenPlIlw(r, static_cast<uint32_t>(302 + vi[4]), kLane[c]);
            for (int k = 0; k < 4; ++k)
            {
                vf[5 + k] = havenLd(r.mem, r.ds, f + kChild[c][k]);
                vf[27 + k] = havenLd(r.mem, r.ds, f + 10u + kChild[c][k]);
            }
            vi[14] = kRet[c];
            vi[11] = static_cast<int16_t>(vi[11] + vi[5]);
            havenPlanetNode(r);
            if (r.abort)
                return;
            vi[5] = havenPlIlw(r, static_cast<uint32_t>(302 + vi[4]), kLane[c]);
            vi[11] = static_cast<int16_t>(vi[11] - vi[5]);
        }
        vi[10] = static_cast<int16_t>(vi[10] - 19);
        vi[4] = static_cast<int16_t>(vi[4] - 1);
        vi[14] = havenPlIlw(r, (static_cast<uint32_t>(vi[10]) & 0xFFFFu) + 9u, 0);
    }

    // Whole program from 0x1800 to the E bit at 0x19c0.
    bool havenNativeRunPlanet(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using namespace havenpl;
        VU1State &s = HV(m_state);
        // the closing kicks at q294 must be a lone tag (NLOOP 0, EOP)
        uint64_t endTag[2];
        std::memcpy(endTag, havenVuQPtr(vuData, dataSize, 294u), 16);
        if ((endTag[0] & 0x7FFFu) != 0u || ((endTag[0] >> 15) & 1u) == 0u)
            return false;
        uint32_t w293;
        std::memcpy(&w293, havenVuQPtr(vuData, dataSize, 293u), 4);
        const int32_t maxDepth = static_cast<int16_t>(w293 & 0xFFFFu);
        if (maxDepth < 0 || maxDepth > 6)
            return false;
        uint32_t w307;
        std::memcpy(&w307, havenVuQPtr(vuData, dataSize, 307u), 4);
        if ((w307 & 0xFFFFu) != 0u)
            return false; // height-mapped clipped leaves (0x2220) are not native

        HavenPlanetRun r;
        r.mem = vuData;
        r.ds = dataSize;
        for (int k = 0; k < 32; ++k)
            r.vf[k] = havenReg(s, k);
        r.acc = _mm_loadu_ps(s.acc);
        for (int k = 0; k < 16; ++k)
            r.vi[k] = s.vi[k];
        r.Q = s.q;
        r.P = s.p;
        r.I = s.i;
        r.one = _mm_set1_ps(1.0f);
        r.v0 = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        for (uint32_t k = 0; k < 4u; ++k)
        {
            r.m288[k] = havenLd(vuData, dataSize, 288u + k); r.m288n[k] = N(r.m288[k]);
            r.m270[k] = havenLd(vuData, dataSize, 270u + k); r.m270n[k] = N(r.m270[k]);
            r.m274[k] = havenLd(vuData, dataSize, 274u + k); r.m274n[k] = N(r.m274[k]);
        }
        r.c292n = N(havenLd(vuData, dataSize, 292u));
        r.c300 = havenLd(vuData, dataSize, 300u); r.c300n = N(r.c300);
        r.c301 = havenLd(vuData, dataSize, 301u); r.c301n = N(r.c301);
        r.c299 = havenLd(vuData, dataSize, 299u);
        uint64_t tagLo = 0;
        // the leaves are joined into one strip (ADC on the first two vertices of each quad), so the
        // direct path is only used for triangle-strip tags
        r.directGs = (memory != nullptr) && havenNativeDirectGsOn() && havenLitTagOk(vuData, dataSize, 268u, 4u, tagLo) &&
                     ((tagLo >> 47) & 7u) == 4u;
        r.tagLo = tagLo;
        r.gs = &gs;
        r.memory = memory;
        r.clip = s.clip & 0xFFFFFFu;
        r.zMax = havenNorm(_mm_cvtss_f32(r.c299));
        r.verts = &tHavenPlanetVerts;
        r.gif = &tHavenPlanetGif;
        r.verts->clear();
        r.gif->clear();
        __m128 *vf = r.vf;
        int32_t *vi = r.vi;

        // 1860..18c8
        vi[10] = 512; vi[2] = 352; vi[3] = 256; vi[4] = 0;
        vi[8] = maxDepth;
        vi[7] = static_cast<int16_t>(vi[8] + 1);
        vi[9] = 0; vi[11] = 0; vi[15] = 416;
        vf[1] = havenLd(vuData, dataSize, 294u);
        havenStoreXyzw(vuData, dataSize, 86u, vf[1]);
        vf[5] = havenLd(vuData, dataSize, 268u);
        havenStoreXyzw(vuData, dataSize, 352u, vf[5]);
        havenStoreXyzw(vuData, dataSize, 384u, vf[5]);
        {
            uint64_t clipTagLo = 0, clipTagHi = 0;
            std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
            std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
            r.clipDirect = r.directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);
        }
        // 18d0..1928
        vf[20] = sub(N(vf[20]), N(vf[20]));
        vf[21] = sel<0xEu>(vf[21], add(vf[20], _mm_set1_ps(64.0f)));
        vf[21] = sel<0x1u>(vf[21], add(vf[20], _mm_set1_ps(126.0f)));
        vf[20] = ftoi(N(vf[21]));
        vf[31] = sub(N(vf[31]), N(vf[31]));
        vf[31] = add(vf[31], r.one);
        vf[21] = havenLd(vuData, dataSize, 302u);
        r.vf21n = N(vf[21]);
        vf[20] = raw<3, 3>(vf[20], vf[21]);                   // LQ.w vf20, 302
        vf[20] = sel<0x1u>(vf[20], ftoi(N(vf[20])));          // FTOI0.w vf20
        for (uint32_t k = 0; k < 4u; ++k)
            vf[1 + k] = havenLd(vuData, dataSize, 264u + k);
        r.m1n = N(vf[1]); r.m2n = N(vf[2]); r.m3n = N(vf[3]); r.m4n = N(vf[4]);
        for (uint32_t k = 0; k < 4u; ++k)
        {
            vf[5 + k] = havenLd(vuData, dataSize, 256u + k);
            vf[27 + k] = havenLd(vuData, dataSize, 260u + k);
        }
        r.I = 1.0f;
        vi[14] = 0x19a0 / 8;
        havenPlanetNode(r);
#ifdef HAVEN_PLANET_STATS
        { static uint64_t ok = 0, ab = 0, lv = 0; (r.abort ? ab : ok)++; lv += r.leaves; fprintf(stderr, "planet ok %llu abort %llu leaves %llu\n", (unsigned long long)ok, (unsigned long long)ab, (unsigned long long)lv); }
#endif
        if (r.abort)
            return false;

        // commit: submit the remaining strips, then the two closing kicks of q294
        havenPlanetFlush(r);
        vi[5] = 294;
        alignas(16) uint8_t endPkt[16];
        std::memcpy(endPkt, havenVuQPtr(vuData, dataSize, 294u), 16);
        havenNativeSubmitGif(gs, memory, endPkt, 16u);
        havenNativeSubmitGif(gs, memory, endPkt, 16u);

        // registers as the program leaves them
        for (int k = 1; k < 32; ++k)
            _mm_storeu_ps(s.vf[k], vf[k]);
        _mm_storeu_ps(s.acc, r.acc);
        for (int k = 1; k < 16; ++k)
            s.vi[k] = vi[k];
        s.q = r.Q;
        s.p = r.P;
        s.i = r.I;
        if (r.lastKind != 0xFFu)
        {
            uint32_t status = 0, sticky = 0;
            s.mac = havenPlMac(r.lastKind, r.lastDest, r.lastA, r.lastB, r.lastC, &status, &sticky);
            const uint32_t current = status & 0xFu;
            s.status = (s.status & 0xFF0u) | current | ((current | sticky) << 6);
        }
        s.clip = r.clip;
        s.pc = 0x19c0u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 01c6c1bf8000033c (lit strips with per-triangle frustum clipping), entry 0x1800.
    // 0x1860..0x19f0: unclipped strip (vi12 == 0), the static lit strip of 01fff93c plus a Z clamp
    //   (MINI.z with q21.z).
    // 0x1a00..0x1cf0: clipped strip (vi12 != 0). Per vertex: clip-space position through vf18..vf21,
    //   clip history q24..q26 + CLIP register, triangles with clip bits (or every triangle when
    //   q[top+2].y != 0) are culled by the shared FCOR test at 0x30 or prepared by 0x1d00 (3 vertices
    //   at q30..q41: viewport pos, (s, t, 1), lit float colour, clip pos) and clipped by the local copy
    //   of the shared Sutherland-Hodgman clipper (0x1e08, same algorithm as 0x06e8), which kicks a
    //   fan from the q86 tag; the strip vertex then gets ADC.
    // -------------------------------------------------------------------------
    constexpr uint64_t kHavenNativeHashC6 = 0xd1c992ceb16d2c73ull; // 0x1800..0x2818: 01c6c1bf8000033c

    // c8 == true: 01c8c8be8000033c (no Z clamp, alpha from the vertex colour w (clipped strip: 1.0 before the
    // light, vf31.w after), no q[top+2].y force, clipper = the shared one at 0x06e8 (fans clamp Z >= 0)).
    bool havenNativeRunC6(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, bool c8 = false)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0, w1 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        std::memcpy(&w1, havenVuQPtr(vuData, dataSize, top + 2u) + 4, 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0 || count / 3 > 69)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 212u + 3u * n > 1024u || top + 3u + 3u * n + 3u > 1024u)
            return false;
        const bool clipped = s.vi[12] != 0;
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;

        // 1868..1898: vf5 = q19, vf22.z = q21.z, copy the tag (210 -> 211), I = 255
        const __m128 vf5 = havenLd(vuData, dataSize, 19u);
        __m128 vf22 = havenReg(s, 22);
        if (!c8)
            vf22 = O::sel(vf22, havenLd(vuData, dataSize, 21u), 0x2u);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);
        s.i = 255.0f;
        const float iReg = 255.0f;
        const float zMax = O::lane(O::N(vf22), 2);
        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf23 = havenReg(s, 23), vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26);
        const __m128 vf27 = havenReg(s, 27), vf28 = havenReg(s, 28), vf29 = havenReg(s, 29);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        int32_t vi8 = s.vi[8];

        if (!clipped)
        {
            __m128 vf9 = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f); // MOVE.xyzw vf9, vf0
            __m128 vf7 = _mm_setzero_ps(), vf8 = _mm_setzero_ps(), vf12 = _mm_setzero_ps(), vf31 = _mm_setzero_ps();
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint32_t qin = top + 3u + 3u * k;
                const uint32_t qout = top + 212u + 3u * k;
                const __m128 vf6 = havenLd(vuData, dataSize, qin);
                const __m128 uvRaw = havenLd(vuData, dataSize, qin + 1u);
                vf31 = havenLd(vuData, dataSize, qin + 2u);
                acc = O::mul(vf4, one);
                acc = O::madd(acc, vf2, O::splat(O::N(vf6), 1));
                acc = O::madd(acc, vf3, O::splat(O::N(vf6), 2));
                vf7 = O::madd(acc, vf1, O::splat(O::N(vf6), 0));
                vf8 = O::itof(uvRaw, 4096.0f);
                acc = O::sel(acc, O::mul(vf24, O::splat(O::N(vf6), 3)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
                vf9 = O::sel(vf9, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xEu);
                vf31 = O::itof0(vf31);
                q = havenVu1Recip(O::lane(vf7, 3));
                vf9 = O::sel(vf9, O::maxs(vf9, 0.0f), 0xEu);
                vi8 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu);
                vf8 = O::sel(vf8, one, 0x2u);
                vf9 = O::sel(vf9, c8 ? vf31 : vf5, 0x1u); // MOVE.w vf9, vf5 (c8: vf31)
                acc = O::sel(acc, O::mul(vf23, one), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf27, O::splat(O::N(vf9), 0)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf28, O::splat(O::N(vf9), 1)), 0xEu);
                vf9 = O::sel(vf9, O::madd(acc, vf29, O::splat(O::N(vf9), 2)), 0xEu);
                vi8 = (vi8 & 1);
                vi8 = static_cast<int16_t>(0 - vi8);
                havenStoreW(vuData, dataSize, qout + 2u, vi8);
                const __m128 qv = _mm_set1_ps(havenNorm(q));
                vf7 = O::mul(vf7, qv);
                vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);
                acc = O::sel(acc, O::mul(vf31, one), 0xEu);
                vf9 = O::sel(vf9, O::madd(acc, vf5, vf9), 0xEu);
                if (!c8)
                    vf7 = O::sel(vf7, O::mins(vf7, zMax), 0x2u); // MINI.z vf7, vf7, vf22
                vf7 = O::ftoi(vf7, 1.0f);
                vf9 = O::sel(vf9, O::mins(vf9, iReg), 0xEu);
                havenStoreXyz(vuData, dataSize, qout + 2u, vf7);
                havenStoreXyz(vuData, dataSize, qout + 0u, vf8);
                vf12 = O::ftoi(vf9, 1.0f);
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf12);
            }
            havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
            _mm_storeu_ps(s.vf[5], vf5);
            _mm_storeu_ps(s.vf[7], vf7);
            _mm_storeu_ps(s.vf[12], vf12);
            _mm_storeu_ps(s.vf[22], vf22);
            _mm_storeu_ps(s.vf[31], vf31);
            _mm_storeu_ps(s.acc, acc);
            s.q = q;
            s.vi[2] = static_cast<int16_t>(top + 3u + 3u * n);
            s.vi[3] = s.vi[2];
            s.vi[4] = 1;
            s.vi[8] = vi8;
            s.vi[13] = static_cast<int32_t>(top);
            s.vi[14] = static_cast<int32_t>(top + 211u);
            s.vi[15] = static_cast<int32_t>(top + 212u + 3u * n);
            s.pc = c8 ? 0x19e0u : 0x19f0u;
            s.ebit = true;
            return true;
        }

        // ---- clipped strip (0x1a00..0x1cf0) ----
        const int32_t vi5 = c8 ? s.vi[5] : static_cast<int16_t>(w1 & 0xFFFFu);
        const __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        const bool clipDirect = directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);
        uint32_t clipReg = s.clip & 0xFFFFFFu;
        __m128 vf7 = _mm_setzero_ps(), vf8 = _mm_setzero_ps(), vf9 = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f), vf31 = _mm_setzero_ps();
        __m128 vf11 = havenReg(s, 11);
        int32_t vi10 = 0;
        // light colour of one input vertex (0x1d60..0x1db8 / 0x1c28..0x1ca8 order differs: see callers)
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 3u * k;
            const uint32_t qout = top + 212u + 3u * k;
            const __m128 vf6 = havenLd(vuData, dataSize, qin);
            const __m128 p = O::N(vf6);
            // 1a48..1a60: clip-space position
            acc = O::mul(vf21, one);
            acc = O::madd(acc, vf19, O::splat(p, 1));
            acc = O::madd(acc, vf20, O::splat(p, 2));
            vf7 = O::madd(acc, vf18, O::splat(p, 0));
            vi8 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu) & 1;
            // 1a68..1a90: shift the clip history q24..q26, CLIP
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 24u), havenVuQPtr(vuData, dataSize, 25u), 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 25u), havenVuQPtr(vuData, dataSize, 26u), 16);
            havenStoreXyzw(vuData, dataSize, 26u, vf7);
            clipReg = ((clipReg << 6) | havenClipFlags(vf7)) & 0xFFFFFFu;
            if (vi8 == 0)
            {
                const int32_t vi1 = static_cast<int16_t>(((clipReg & 0x3FFFFu) != 0u ? 1 : 0) + (c8 ? 0 : vi5));
                if (vi1 != 0)
                {
                    vi10 = 1;
                    if (!havenClipAllOutside(clipReg))
                    {
                        // 0x1d00: prepare the triangle (newest at q38, then q34, q30)
                        HavenClipVert poly[8];
                        for (int i = 3; i >= 1; --i)
                        {
                            const uint32_t qv3 = qin - 3u * static_cast<uint32_t>(3 - i);
                            const uint32_t qo = 30u + 4u * static_cast<uint32_t>(i - 1);
                            const __m128 v6 = havenLd(vuData, dataSize, qv3);
                            const __m128 pp = O::N(v6);
                            acc = O::mul(vf4, one);
                            acc = O::madd(acc, vf2, O::splat(pp, 1));
                            acc = O::madd(acc, vf3, O::splat(pp, 2));
                            vf7 = O::madd(acc, vf1, O::splat(pp, 0));
                            havenStoreXyzw(vuData, dataSize, qo + 0u, vf7);
                            vf11 = O::sel(vf11, one, 0x2u); // MR32.z vf11, vf0
                            vf8 = O::itof(havenLd(vuData, dataSize, qv3 + 1u), 4096.0f);
                            vf31 = O::itof0(havenLd(vuData, dataSize, qv3 + 2u));
                            vf11 = O::sel(vf11, O::add(vf8, _mm_setzero_ps()), 0xCu);
                            acc = O::sel(acc, O::mul(vf24, O::splat(pp, 3)), 0xEu);
                            acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
                            vf9 = O::sel(vf9, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xEu);
                            const __m128 vf10 = havenLd(vuData, dataSize, 23u + static_cast<uint32_t>(i));
                            vf9 = O::sel(vf9, O::maxs(vf9, 0.0f), 0xEu);
                            acc = O::sel(acc, O::mul(vf27, O::splat(O::N(vf9), 0)), 0xEu);
                            acc = O::sel(acc, O::madd(acc, vf28, O::splat(O::N(vf9), 1)), 0xEu);
                            havenStoreXyzw(vuData, dataSize, qo + 3u, vf10);
                            havenStoreXyzw(vuData, dataSize, qo + 1u, vf11);
                            vf9 = O::sel(vf9, O::madd(acc, vf29, O::splat(O::N(vf9), 2)), 0xEu);
                            vf9 = O::sel(vf9, O::add(vf9, vf23), 0xEu);
                            vf9 = O::mul(vf5, vf9);
                            vf9 = O::sel(vf9, O::add(vf9, vf31), 0xEu);
                            vf9 = O::sel(vf9, c8 ? vf31 : vf5, 0x1u);
                            vf9 = O::sel(vf9, O::mins(vf9, iReg), 0xEu);
                            havenStoreXyzw(vuData, dataSize, qo + 2u, vf9);
                        }
                        for (int j = 0; j < 3; ++j)
                        {
                            const uint32_t qo = 30u + 4u * static_cast<uint32_t>(j);
                            poly[j].vp = O::N(havenLd(vuData, dataSize, qo + 0u));
                            poly[j].uv = O::N(havenLd(vuData, dataSize, qo + 1u));
                            poly[j].rgba = O::N(havenLd(vuData, dataSize, qo + 2u));
                            poly[j].clip = O::N(havenLd(vuData, dataSize, qo + 3u));
                        }
                        const int nPoly = havenClipPolygon5Planes(poly, clipReg & 0x3FFFFu);
                        if (nPoly >= 3)
                            havenEmitClipFan(gs, memory, vuData, dataSize, poly, nPoly, clipDirect, c8, !c8, zMax);
                        // 0x2140: the clipper ends by re-CLIPping q25 / q26
                        clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 25u))) & 0xFFFFFFu;
                        clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 26u))) & 0xFFFFFFu;
                    }
                }
            }
            // 1c00..1ce0: strip vertex
            vf9 = O::sel(vf9, c8 ? one : vf5, 0x1u); // MOVE.w vf9, vf5 (c8: vf0)
            acc = O::mul(vf1, O::splat(p, 0));
            acc = O::madd(acc, vf2, O::splat(p, 1));
            acc = O::madd(acc, vf3, O::splat(p, 2));
            vf7 = O::madd(acc, vf4, one);
            vf8 = O::itof(havenLd(vuData, dataSize, qin + 1u), 4096.0f);
            vi8 = static_cast<int16_t>(0 - vi8);
            vf31 = havenLd(vuData, dataSize, qin + 2u);
            q = havenVu1Recip(O::lane(vf7, 3));
            vi8 = static_cast<int16_t>(vi8 - vi10);
            acc = O::sel(acc, O::mul(vf24, O::splat(p, 3)), 0xEu);
            vf31 = O::itof0(vf31);
            acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
            vf9 = O::sel(vf9, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xEu);
            vf8 = O::sel(vf8, one, 0x2u);
            vf9 = O::sel(vf9, O::maxs(vf9, 0.0f), 0xEu);
            acc = O::sel(acc, O::mul(vf27, O::splat(O::N(vf9), 0)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf28, O::splat(O::N(vf9), 1)), 0xEu);
            vf9 = O::sel(vf9, O::madd(acc, vf29, O::splat(O::N(vf9), 2)), 0xEu);
            vf9 = O::sel(vf9, O::add(vf9, vf23), 0xEu);
            vi10 = 0;
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf7 = O::mul(vf7, qv);
            if (!c8)
                vf7 = O::sel(vf7, O::mins(vf7, zMax), 0x2u);
            vf7 = O::ftoi(vf7, 1.0f);
            vf9 = O::mul(vf5, vf9);
            vf9 = O::sel(vf9, O::add(vf9, vf31), 0xEu);
            vf9 = O::sel(vf9, c8 ? vf31 : vf5, 0x1u);
            vf9 = O::sel(vf9, O::mins(vf9, iReg), 0xEu);
            vf9 = O::ftoi(vf9, 1.0f);
            vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);
            havenStoreW(vuData, dataSize, qout + 2u, vi8);
            havenStoreXyz(vuData, dataSize, qout + 2u, vf7);
            havenStoreXyzw(vuData, dataSize, qout + 1u, vf9);
            havenStoreXyz(vuData, dataSize, qout + 0u, vf8);
        }
        havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
        s.clip = clipReg;
        _mm_storeu_ps(s.vf[5], vf5);
        _mm_storeu_ps(s.vf[7], vf7);
        _mm_storeu_ps(s.vf[8], vf8);
        _mm_storeu_ps(s.vf[9], vf9);
        _mm_storeu_ps(s.vf[11], vf11);
        _mm_storeu_ps(s.vf[22], vf22);
        _mm_storeu_ps(s.vf[31], vf31);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[2] = static_cast<int16_t>(top + 3u + 3u * n);
        s.vi[3] = s.vi[2];
        s.vi[4] = 1;
        s.vi[5] = vi5;
        s.vi[8] = vi8;
        s.vi[10] = 0;
        s.vi[13] = static_cast<int32_t>(top + 212u + 3u * n);
        s.vi[14] = static_cast<int32_t>(top + 211u);
        s.vi[15] = 256;
        s.pc = c8 ? 0x1ce0u : 0x1cf0u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 01e609c88000033c (environment-mapped strips), entry 0x1800 (B 0x1850).
    // UV = clamp(screen.xy * q21.xy + q20.xy + normal.xy * q20.z, q21.zw), Z = q20.w, raw vertex colour.
    // 0x18c8..0x19f8 unclipped; 0x1a08..0x1d08 clipped (prep 0x1d18 stores normal.xy * q20.z as the
    // attribute, local copy of the shared clipper at 0x1f38, emission 0x21f8 applies the env map per vertex).
    // -------------------------------------------------------------------------
    // Fan of the 01e609c8 clipper (0x21f8): STQ = (u, v, 1) without Q, XYZ already projected (Z = q20.w).
    inline void havenEmitEnvFan(GS &gs, PS2Memory *memory, const uint8_t *vuData, uint32_t dataSize,
                                const HavenClipVert *poly, int nPoly, bool clipDirect)
    {
        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        alignas(16) uint8_t fanPkt[(1u + 8u * 3u) * 16u];
        alignas(16) uint8_t natFanPkt[sizeof(HavenNativePacketHeader) + 8u * sizeof(HavenNativeVertex)];
        HavenNativeVertex *nvs = reinterpret_cast<HavenNativeVertex *>(natFanPkt + sizeof(HavenNativePacketHeader));
        if (clipDirect)
        {
            HavenNativePacketHeader fhdr{};
            fhdr.magic0 = kHavenNativeMagic0;
            fhdr.magic1 = kHavenNativeMagic1;
            fhdr.primReg = static_cast<uint32_t>((clipTagLo >> 47) & 0x7FFu);
            fhdr.vertexCount = static_cast<uint16_t>(nPoly);
            fhdr.pre = ((clipTagLo >> 46) & 1u) ? 1u : 0u;
            std::memcpy(natFanPkt, &fhdr, sizeof(fhdr));
        }
        else
        {
            const uint64_t fanLo = (clipTagLo & ~0xFFFFull) | static_cast<uint64_t>(nPoly | 0x8000u);
            std::memcpy(fanPkt, &fanLo, 8);
            std::memcpy(fanPkt + 8, &clipTagHi, 8);
        }
        for (int j = 0; j < nPoly; ++j)
        {
            alignas(16) float stq[4];
            alignas(16) uint32_t xyz[4], col[4];
            _mm_store_ps(stq, poly[j].uv);
            _mm_store_si128(reinterpret_cast<__m128i *>(xyz), havenSseFtoi0(havenSseNorm(poly[j].vp)));
            _mm_store_si128(reinterpret_cast<__m128i *>(col), havenSseFtoi0(havenSseNorm(poly[j].rgba)));
            xyz[3] = 0u;
            if (clipDirect)
            {
                HavenNativeVertex &nv = nvs[j];
                nv.x = static_cast<float>(static_cast<uint16_t>(xyz[0] & 0xFFFFu)) * (1.0f / 16.0f);
                nv.y = static_cast<float>(static_cast<uint16_t>(xyz[1] & 0xFFFFu)) * (1.0f / 16.0f);
                nv.z = static_cast<double>(static_cast<float>(xyz[2]));
                nv.s = stq[0]; nv.t = stq[1]; nv.q = stq[2];
                nv.rgba = (col[0] & 0xFFu) | ((col[1] & 0xFFu) << 8) | ((col[2] & 0xFFu) << 16) | ((col[3] & 0xFFu) << 24);
                nv.u = 0u; nv.v = 0u; nv.fog = 0u; nv.adc = 0u; nv.pad = 0u;
            }
            else
            {
                uint8_t *fd = fanPkt + (1u + 3u * static_cast<uint32_t>(j)) * 16u;
                std::memcpy(fd + 0, stq, 16);
                std::memcpy(fd + 16, col, 16);
                std::memcpy(fd + 32, xyz, 16);
            }
        }
        if (clipDirect)
            havenNativeSubmitGif(gs, memory, natFanPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + static_cast<uint32_t>(nPoly) * sizeof(HavenNativeVertex)));
        else
            havenNativeSubmitGif(gs, memory, fanPkt, (1u + 3u * static_cast<uint32_t>(nPoly)) * 16u);
    }

    template <bool kVariantA9 = false>
    bool havenNativeRunE6(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0 || count / 3 > 69)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 212u + 3u * n > 1024u || top + 3u + 3u * n + 3u > 1024u)
            return false;
        const bool clipped = s.vi[12] != 0;
        if constexpr (kVariantA9)
        {
            if (clipped)
                return false;
        }
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;
        const __m128 one = _mm_set1_ps(1.0f);
        // 1858..18b0
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);
        const __m128 vf5Const = kVariantA9 ? O::ftoi(havenLd(vuData, dataSize, 19u), 1.0f) : _mm_setzero_ps();
        const __m128 vf28 = havenLd(vuData, dataSize, 20u), vf29 = havenLd(vuData, dataSize, 21u);
        const __m128 n28 = O::N(vf28), n29 = O::N(vf29);
        __m128 vf30 = havenReg(s, 30);
        vf30 = O::sel(vf30, O::add(_mm_setzero_ps(), O::splat(n29, 2)), 0x8u);
        vf30 = O::sel(vf30, O::add(_mm_setzero_ps(), O::splat(n29, 3)), 0x4u);
        const __m128 n30 = O::N(vf30);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26), vf27 = havenReg(s, 27);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        auto minXY = [&](__m128 v) { return O::sel(v, _mm_min_ps(O::N(v), n30), 0xCu); };
        // screen-space env map: ACC.xy = scr * q21; ACC.xy += q20 * 1; uv.xy = ACC + a * b
        auto envUv = [&](__m128 scr, __m128 uvOld, __m128 a, __m128 b)
        {
            acc = O::sel(acc, O::mul(scr, vf29), 0xCu);
            acc = O::sel(acc, O::madd(acc, vf28, one), 0xCu);
            return O::sel(uvOld, O::madd(acc, a, b), 0xCu);
        };
        if (!clipped)
        {
            __m128 vf10 = havenReg(s, 10), vf11 = havenReg(s, 11), vf12 = havenReg(s, 12), vf13 = havenReg(s, 13), vf9 = havenReg(s, 9), vf7 = vf9;
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint32_t qin = top + 3u + 3u * k, qout = top + 212u + 3u * k;
                vf10 = O::sel(vf10, one, 0x2u); // MR32.z vf10, vf0
                const __m128 vf6 = havenLd(vuData, dataSize, qin);
                const __m128 vf8 = havenLd(vuData, dataSize, qin + 1u);
                const __m128 vf5 = kVariantA9 ? vf5Const : havenLd(vuData, dataSize, qin + 2u);
                const __m128 p = O::N(vf6);
                acc = O::mul(vf4, one);
                acc = O::madd(acc, vf2, O::splat(p, 1));
                acc = O::madd(acc, vf3, O::splat(p, 2));
                vf7 = O::madd(acc, vf1, O::splat(p, 0));
                vf9 = O::sel(vf9, O::itof(vf8, 4096.0f), 0x3u);
                q = havenVu1Recip(O::lane(vf7, 3));
                acc = O::sel(acc, O::mul(vf24, O::splat(p, 3)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf9), 2)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(vf9), 3)), 0xEu);
                vf9 = O::sel(vf9, O::madd(acc, vf27, one), 0xEu);
                const __m128 vf14 = O::mul(vf7, one);
                vf10 = O::sel(vf10, O::mul(vf9, one), 0xCu);
                const __m128 qVec = _mm_set1_ps(havenNorm(q));
                vf12 = O::mul(vf14, qVec);
                vf10 = envUv(vf12, vf10, vf10, O::splat(n28, 2));
                if constexpr (!kVariantA9)
                    vf12 = O::sel(vf12, O::splat(vf28, 3), 0x2u); // MR32.z vf12, vf28
                vf10 = minXY(vf10);
                if constexpr (kVariantA9)
                    vf11 = O::sel(vf11, O::mul(vf10, qVec), 0xEu);
                vf13 = O::sel(vf13, O::ftoi(vf12, 1.0f), 0xEu);
                vf13 = O::sel(vf13, vf6, 0x1u); // LQ.w vf13, pos
                havenStoreXyz(vuData, dataSize, qout + 0u, kVariantA9 ? vf11 : vf10);
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf5);
                havenStoreXyzw(vuData, dataSize, qout + 2u, vf13);
            }
            havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
            if constexpr (kVariantA9)
            {
                _mm_storeu_ps(s.vf[5], vf5Const);
                _mm_storeu_ps(s.vf[11], vf11);
            }
            _mm_storeu_ps(s.vf[7], vf7); _mm_storeu_ps(s.vf[9], vf9); _mm_storeu_ps(s.vf[10], vf10);
            _mm_storeu_ps(s.vf[12], vf12); _mm_storeu_ps(s.vf[13], vf13);
            _mm_storeu_ps(s.vf[28], vf28); _mm_storeu_ps(s.vf[29], vf29); _mm_storeu_ps(s.vf[30], vf30);
            _mm_storeu_ps(s.acc, acc);
            s.q = q;
            s.vi[2] = static_cast<int16_t>(top + 3u + 3u * n);
            s.vi[3] = s.vi[2];
            s.vi[13] = static_cast<int32_t>(top);
            s.vi[14] = static_cast<int32_t>(top + 211u);
            s.vi[15] = static_cast<int32_t>(top + 212u + 3u * n);
            s.pc = kVariantA9 ? 0x1a08u : 0x19f8u;
            s.ebit = true;
            return true;
        }

        // ---- clipped (0x1a08..0x1d08) ----
        const __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        const bool clipDirect = directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);
        uint32_t clipReg = s.clip & 0xFFFFFFu;
        __m128 vf7 = havenReg(s, 7), vf8 = havenReg(s, 8), vf9 = havenReg(s, 9), vf31 = havenReg(s, 31);
        int32_t vi8 = s.vi[8];
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 3u * k, qout = top + 212u + 3u * k;
            const __m128 vf6 = havenLd(vuData, dataSize, qin);
            const __m128 p = O::N(vf6);
            acc = O::mul(vf21, one);
            acc = O::madd(acc, vf19, O::splat(p, 1));
            acc = O::madd(acc, vf20, O::splat(p, 2));
            const __m128 vf11 = O::madd(acc, vf18, O::splat(p, 0));
            acc = O::mul(vf1, O::splat(p, 0));
            vi8 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu) & 1;
            acc = O::madd(acc, vf2, O::splat(p, 1));
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 24u), havenVuQPtr(vuData, dataSize, 25u), 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 25u), havenVuQPtr(vuData, dataSize, 26u), 16);
            clipReg = ((clipReg << 6) | havenClipFlags(vf11)) & 0xFFFFFFu;
            acc = O::madd(acc, vf3, O::splat(p, 2));
            vf7 = O::madd(acc, vf4, one);
            vf8 = havenLd(vuData, dataSize, qin + 1u);
            vf8 = O::sel(vf8, O::itof(vf8, 4096.0f), 0x3u);
            acc = O::sel(acc, O::mul(vf24, O::splat(p, 3)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xCu);
            vf8 = O::sel(vf8, O::madd(acc, vf27, one), 0xCu);
            vf8 = O::sel(vf8, one, 0x2u); // MR32.z vf8, vf0
            havenStoreXyzw(vuData, dataSize, 26u, vf11);
            if (vi8 == 0 && (clipReg & 0x3FFFFu) != 0u)
            {
                vi8 = 1;
                if (!havenClipAllOutside(clipReg))
                {
                    // 0x1d18: the three vertices (newest at q38)
                    for (int i = 3; i >= 1; --i)
                    {
                        const uint32_t qv = qin - 3u * static_cast<uint32_t>(3 - i);
                        const uint32_t qo = 30u + 4u * static_cast<uint32_t>(i - 1);
                        const __m128 v6 = havenLd(vuData, dataSize, qv);
                        const __m128 pp = O::N(v6);
                        vf9 = O::sel(vf9, one, 0x2u); // MR32.z vf9, vf0
                        acc = O::mul(vf4, one);
                        acc = O::madd(acc, vf2, O::splat(pp, 1));
                        acc = O::madd(acc, vf3, O::splat(pp, 2));
                        const __m128 pv7 = O::madd(acc, vf1, O::splat(pp, 0));
                        __m128 u8 = havenLd(vuData, dataSize, qv + 1u);
                        u8 = O::sel(u8, O::itof(u8, 4096.0f), 0x3u);
                        acc = O::sel(acc, O::mul(vf24, O::splat(pp, 3)), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(u8), 2)), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(u8), 3)), 0xCu);
                        vf9 = O::sel(vf9, O::madd(acc, vf27, one), 0xCu);
                        vf31 = O::itof0(havenLd(vuData, dataSize, qv + 2u));
                        vf9 = O::sel(vf9, O::mul(vf9, O::splat(n28, 2)), 0xCu);
                        havenStoreXyzw(vuData, dataSize, qo + 0u, pv7);
                        havenStoreXyzw(vuData, dataSize, qo + 2u, vf31);
                        std::memcpy(havenVuQPtrMut(vuData, dataSize, qo + 3u), havenVuQPtr(vuData, dataSize, 23u + static_cast<uint32_t>(i)), 16);
                        havenStoreXyzw(vuData, dataSize, qo + 1u, vf9);
                    }
                    HavenClipVert poly[8];
                    for (int j = 0; j < 3; ++j)
                    {
                        const uint32_t qo = 30u + 4u * static_cast<uint32_t>(j);
                        poly[j].vp = O::N(havenLd(vuData, dataSize, qo + 0u));
                        poly[j].uv = O::N(havenLd(vuData, dataSize, qo + 1u));
                        poly[j].rgba = O::N(havenLd(vuData, dataSize, qo + 2u));
                        poly[j].clip = O::N(havenLd(vuData, dataSize, qo + 3u));
                    }
                    const int nPoly = havenClipPolygon5Planes(poly, clipReg & 0x3FFFFu);
                    if (nPoly >= 3)
                    {
                        // 0x21f8 emission: env-mapped UV per clipped vertex, Z = q20.w
                        HavenClipVert out[8];
                        for (int j = 0; j < nPoly; ++j)
                        {
                            const float qv = havenVu1Recip(O::lane(poly[j].vp, 3));
                            __m128 scr = O::mul(poly[j].vp, _mm_set1_ps(qv));
                            __m128 uv = O::sel(poly[j].uv, one, 0x2u);
                            uv = envUv(scr, uv, uv, one);
                            uv = minXY(uv);
                            out[j] = poly[j];
                            out[j].uv = uv;
                            out[j].vp = O::sel(scr, O::splat(vf28, 3), 0x2u);
                        }
                        havenEmitEnvFan(gs, memory, vuData, dataSize, out, nPoly, clipDirect);
                    }
                    clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 25u))) & 0xFFFFFFu;
                    clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 26u))) & 0xFFFFFFu;
                }
            }
            // 0x1c38: strip vertex
            q = havenVu1Recip(O::lane(vf7, 3));
            vf31 = havenLd(vuData, dataSize, qin + 2u);
            vi8 = static_cast<int16_t>(0 - vi8);
            havenStoreXyzw(vuData, dataSize, qout + 1u, vf31);
            vf7 = O::mul(vf7, _mm_set1_ps(havenNorm(q)));
            havenStoreW(vuData, dataSize, qout + 2u, vi8);
            vf8 = envUv(vf7, vf8, vf8, O::splat(n28, 2));
            vf7 = O::sel(vf7, O::splat(vf28, 3), 0x2u); // MR32.z vf7, vf28
            vf8 = minXY(vf8);
            vf7 = O::ftoi(vf7, 1.0f);
            havenStoreXyz(vuData, dataSize, qout + 0u, vf8);
            havenStoreXyz(vuData, dataSize, qout + 2u, vf7);
        }
        havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
        s.clip = clipReg;
        _mm_storeu_ps(s.vf[7], vf7); _mm_storeu_ps(s.vf[8], vf8); _mm_storeu_ps(s.vf[9], vf9);
        _mm_storeu_ps(s.vf[28], vf28); _mm_storeu_ps(s.vf[29], vf29); _mm_storeu_ps(s.vf[30], vf30);
        _mm_storeu_ps(s.vf[31], vf31);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[8] = vi8;
        s.vi[14] = static_cast<int32_t>(top + 211u);
        s.vi[15] = 256;
        s.pc = 0x1d08u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 0020ad628000033c particle sprites, entries 0x1990 / 0x1ba0 / 0x1bf0 (B 0x1990).
    // Per sprite (2 input qwords: position + birth time, velocity + frame rate): age = q59.w - birth,
    // pos += vel * age (+ q59.y * age^2 on y), frame lerp between q64+2i.. tables, projected through
    // vf1..vf4, four corners clamped to [vf6.x, vf6.y], 9 output qwords. Culled when the frame is past
    // vf23.w, the age is negative or w < vf7.w: the three FSANDs read the sign of the SUB.w issued 4
    // cycles before (checked against the reference interpreter's flag pipeline).
    // -------------------------------------------------------------------------
    // -------------------------------------------------------------------------
    // Send a finished single-tag PACKED GIF packet (regs RGBAQ / ST / UV / XYZ2, PRE set, triangle
    // prims or untextured sprites) to the GS as one native vertex packet when the direct path is on;
    // anything else goes as the normal GIF packet.
    // -------------------------------------------------------------------------
    inline thread_local std::vector<uint8_t> tHavenGifNative;
    inline void havenSubmitGifMaybeNative(GS &gs, PS2Memory *memory, const uint8_t *pkt, uint32_t bytes)
    {
        auto raw = [&]() { havenNativeSubmitGif(gs, memory, pkt, bytes); };
#ifdef HAVEN_TEST_GIFCONV
        if (!havenNativeDirectGsOn() || bytes < 32u)
#else
        if (memory == nullptr || !havenNativeDirectGsOn() || bytes < 32u)
#endif
            return raw();

        struct TagInfo
        {
            uint32_t dataOff;
            uint32_t nloop;
            uint32_t nreg;
            uint32_t prim;
            uint64_t hi;
        };
        TagInfo tags[64];
        uint32_t tagCount = 0;
        uint32_t pos = 0;
        uint32_t totalMaxVerts = 0;
        bool sawEop = false;
        while (pos + 16u <= bytes)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, pkt + pos, 8);
            std::memcpy(&hi, pkt + pos + 8, 8);
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
            const bool eop = ((lo >> 15) & 1u) != 0u;
            const bool pre = ((lo >> 46) & 1u) != 0u;
            const uint32_t prim = static_cast<uint32_t>((lo >> 47) & 0x7FFu);
            const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
            const uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu) ? static_cast<uint32_t>((lo >> 60) & 0xFu) : 16u;
            if (flg != 0u)
                return raw();
            const uint64_t tagBytes = 16ull + static_cast<uint64_t>(nloop) * nreg * 16ull;
            if (pos + tagBytes > bytes)
                return raw();
            if (nloop != 0u)
            {
                const uint32_t type = prim & 7u;
                if (!pre || !(type == 3u || type == 4u || type == 5u || type == 6u))
                    return raw();
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    const uint32_t id = static_cast<uint32_t>((hi >> (4u * r)) & 0xFu);
                    if (id != 1u && id != 2u && id != 3u && id != 4u && id != 5u)
                        return raw();
                }
                if (tagCount >= 64u)
                    return raw();
                tags[tagCount++] = {pos + 16u, nloop, nreg, prim, hi};
                totalMaxVerts += nloop * nreg;
            }
            pos += static_cast<uint32_t>(tagBytes);
            if (eop)
            {
                sawEop = true;
                break;
            }
        }
        if (!sawEop || pos != bytes || tagCount == 0u || totalMaxVerts > 65535u)
            return raw();

        // Build all tag native packets atomically before submitting so any incomplete state falls back cleanly.
        std::vector<uint8_t> &out = tHavenGifNative;
        out.resize(static_cast<size_t>(tagCount) * sizeof(HavenNativePacketHeader) +
                   static_cast<size_t>(totalMaxVerts) * sizeof(HavenNativeVertex));
        uint32_t pktOffsets[64];
        uint32_t pktSizes[64];
        uint32_t emitCount = 0;
        size_t outPos = 0;

        HavenNativeVertex cur{};
        cur.q = 1.0f;
        bool haveCol = false, haveSt = false, haveUv = false;

        for (uint32_t ti = 0; ti < tagCount; ++ti)
        {
            const TagInfo &tg = tags[ti];
            const bool tme = ((tg.prim >> 4) & 1u) != 0u;
            const bool fst = ((tg.prim >> 8) & 1u) != 0u;
            const size_t hdrPos = outPos;
            HavenNativeVertex *vs = reinterpret_cast<HavenNativeVertex *>(out.data() + hdrPos + sizeof(HavenNativePacketHeader));
            uint32_t nv = 0;
            const uint8_t *d = pkt + tg.dataOff;
            for (uint32_t l = 0; l < tg.nloop; ++l)
            {
                for (uint32_t r = 0; r < tg.nreg; ++r, d += 16)
                {
                    uint32_t w[4];
                    std::memcpy(w, d, 16);
                    switch ((tg.hi >> (4u * r)) & 0xFu)
                    {
                    case 1u: // RGBAQ
                        cur.rgba = (w[0] & 0xFFu) | ((w[1] & 0xFFu) << 8) | ((w[2] & 0xFFu) << 16) | ((w[3] & 0xFFu) << 24);
                        haveCol = true;
                        break;
                    case 2u: // ST (+ Q)
                        std::memcpy(&cur.s, &w[0], 4);
                        std::memcpy(&cur.t, &w[1], 4);
                        std::memcpy(&cur.q, &w[2], 4);
                        haveSt = true;
                        break;
                    case 3u: // UV
                        cur.u = static_cast<uint16_t>(w[0] & 0x3FFFu);
                        cur.v = static_cast<uint16_t>(w[1] & 0x3FFFu);
                        haveUv = true;
                        break;
                    case 4u: // XYZF2
                    {
                        if (!haveCol || (tme && !(fst ? haveUv : haveSt)))
                            return raw();
                        HavenNativeVertex &v = vs[nv++];
                        v = cur;
                        v.x = static_cast<float>(static_cast<uint16_t>(w[0] & 0xFFFFu)) * (1.0f / 16.0f);
                        v.y = static_cast<float>(static_cast<uint16_t>(w[1] & 0xFFFFu)) * (1.0f / 16.0f);
                        v.z = static_cast<double>(static_cast<float>((w[2] >> 4) & 0xFFFFFFu));
                        v.fog = static_cast<uint8_t>((w[3] >> 4) & 0xFFu);
                        v.adc = static_cast<uint8_t>((w[3] >> 15) & 1u);
                        v.pad = 0u;
                        break;
                    }
                    default: // XYZ2 (5)
                    {
                        if (!haveCol || (tme && !(fst ? haveUv : haveSt)))
                            return raw();
                        HavenNativeVertex &v = vs[nv++];
                        v = cur;
                        v.x = static_cast<float>(static_cast<uint16_t>(w[0] & 0xFFFFu)) * (1.0f / 16.0f);
                        v.y = static_cast<float>(static_cast<uint16_t>(w[1] & 0xFFFFu)) * (1.0f / 16.0f);
                        v.z = static_cast<double>(static_cast<float>(w[2]));
                        v.fog = 0u;
                        v.adc = static_cast<uint8_t>((w[3] >> 15) & 1u);
                        v.pad = 0u;
                        break;
                    }
                    }
                }
            }
            if (nv == 0u || nv > 65535u)
                return raw();
            HavenNativePacketHeader hdr{};
            hdr.magic0 = kHavenNativeMagic0;
            hdr.magic1 = kHavenNativeMagic1;
            hdr.primReg = tg.prim;
            hdr.vertexCount = static_cast<uint16_t>(nv);
            hdr.pre = 1u;
            hdr.flags = 0u;
            std::memcpy(out.data() + hdrPos, &hdr, sizeof(hdr));
            const uint32_t pktBytes = static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + nv * sizeof(HavenNativeVertex));
            pktOffsets[emitCount] = static_cast<uint32_t>(hdrPos);
            pktSizes[emitCount] = pktBytes;
            ++emitCount;
            outPos = hdrPos + pktBytes;
        }
        for (uint32_t i = 0; i < emitCount; ++i)
            havenNativeSubmitGif(gs, memory, out.data() + pktOffsets[i], pktSizes[i]);
    }

    inline __m128 havenNSub(__m128 a, __m128 b) { return havenSseNorm(_mm_sub_ps(havenSseNorm(a), havenSseNorm(b))); }

    bool havenNativeRunTTSprites(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top), 4);
        const uint32_t count = static_cast<uint32_t>(static_cast<int16_t>(w0 & 0xFFFFu) & s.vi[11]);
        if (count == 0u || count > 100u)
            return false;
        const uint32_t outTag = top + 2u * count + 1u;
        if (outTag + 1u + 9u * count > 1024u || top + 3u + 2u * count > 1024u)
            return false;
        uint64_t tagLo = 0;
        std::memcpy(&tagLo, havenVuQPtr(vuData, dataSize, top), 8);
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (((tagLo >> 15) & 1u) == 0u || ((tagLo >> 58) & 3u) != 0u || nloop * (nreg ? nreg : 16u) != 9u * count)
            return false;

        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 zero = _mm_setzero_ps();
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf5 = havenReg(s, 5), vf6 = havenReg(s, 6), vf7 = havenReg(s, 7), vf23 = havenReg(s, 23);
        const __m128 vf14 = havenReg(s, 14), vf25 = havenReg(s, 25), vf27 = havenReg(s, 27), vf28 = havenReg(s, 28);
        const __m128 n6 = O::N(vf6);
        const __m128 lo = O::splat(n6, 0), hi = O::splat(n6, 1);
        __m128 vf12 = havenReg(s, 12), vf15 = havenReg(s, 15), vf16 = havenReg(s, 16), vf17 = havenReg(s, 17);
        __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        __m128 vf22 = havenReg(s, 22), vf24 = havenReg(s, 24), vf26 = havenReg(s, 26), vf29 = havenReg(s, 29), vf30 = havenReg(s, 30);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        auto signW = [](__m128 r) { return (_mm_movemask_ps(r) & 8) ? 2 : 0; };

        // 1990..1a00
        vf24 = havenNSub(vf24, vf24);
        vf26 = havenLd(vuData, dataSize, top + 1u);
        vf18 = havenLd(vuData, dataSize, top + 2u);
        vf30 = havenLd(vuData, dataSize, top);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, outTag), havenVuQPtr(vuData, dataSize, top), 16);
        {
            const __m128 r = havenNSub(vf5, vf26);
            vf26 = O::sel(vf26, r, 0x1u);
        }
        int32_t vi7 = signW(vf26);
        vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
        vf18 = O::mul(vf18, O::splat(O::N(vf26), 3));
        vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
        int32_t vi9 = 0, vi12 = 0;
        bool lastCulled = false;
        for (uint32_t k = 0; k < count; ++k)
        {
            const uint32_t o = outTag + 1u + 9u * k; // vi5 - 9
            vf26 = O::sel(vf26, O::add(vf26, vf18), 0xEu);
            vi9 = static_cast<int16_t>(O::bits(vf17, 3) & 0xFFFFu);
            vf17 = O::sel(vf17, O::itof0(vf17), 0x1u);
            vf20 = O::sel(vf20, O::mul(vf5, O::splat(O::N(vf20), 3)), 0x4u);
            acc = O::mul(vf4, one);
            acc = O::madd(acc, vf1, O::splat(O::N(vf26), 0));
            vi9 = (vi9 & 63) * 2;
            vf17 = O::sel(vf17, havenNSub(vf18, vf17), 0x1u);
            vf26 = O::sel(vf26, O::add(vf26, vf20), 0x4u);
            vf29 = havenLd(vuData, dataSize, 66u + static_cast<uint32_t>(vi9));
            acc = O::madd(acc, vf3, O::splat(O::N(vf26), 2));
            vf18 = O::sel(vf18, havenNSub(vf23, vf18), 0x1u);
            vi12 = signW(vf18);
            vf30 = havenLd(vuData, dataSize, 67u + static_cast<uint32_t>(vi9));
            vf20 = O::sel(vf20, havenNSub(one, vf17), 0x1u);
            vf15 = havenLd(vuData, dataSize, 64u + static_cast<uint32_t>(vi9));
            const __m128 frac = O::splat(O::N(vf17), 3);
            vf29 = O::mul(vf29, frac);
            vf19 = havenLd(vuData, dataSize, 65u + static_cast<uint32_t>(vi9));
            vf16 = O::madd(acc, vf2, O::splat(O::N(vf26), 1));
            vf30 = O::sel(vf30, O::mul(vf30, frac), 0xCu);
            const __m128 w20 = O::splat(O::N(vf20), 3);
            acc = O::mul(vf15, w20);
            havenStoreXyzw(vuData, dataSize, o + 1u, vf15);
            vf15 = O::madd(acc, vf29, one);
            vf26 = havenLd(vuData, dataSize, top + 3u + 2u * k); // next sprite (past the end on the last one, like the VU)
            vf24 = O::sel(vf24, havenNSub(vf16, vf7), 0x1u);
            const int32_t sW = signW(vf24);
            q = havenVu1Recip(O::lane(vf16, 3));
            acc = O::sel(acc, O::mul(vf19, w20), 0xCu);
            vi12 += vi7;
            vf19 = O::sel(vf19, O::madd(acc, vf30, one), 0xCu);
            vf18 = havenLd(vuData, dataSize, top + 4u + 2u * k);
            vf26 = O::sel(vf26, havenNSub(vf5, vf26), 0x1u);
            const int32_t sAgeNext = signW(vf26);
            vf12 = O::sel(vf12, vf16, 0x2u);                    // MOVE.z vf12, vf16
            vf22 = O::sel(vf22, O::add(zero, O::splat(O::N(vf15), 2)), 0x8u);
            vf22 = O::sel(vf22, O::add(zero, O::splat(O::N(vf15), 3)), 0x4u);
            vf21 = O::sel(vf21, vf16, 0x2u);                    // MOVE.z vf21, vf16
            vf12 = O::sel(vf12, O::add(vf16, vf15), 0xCu);
            vi12 += sW;
            vf16 = O::sel(vf16, O::add(vf16, vf19), 0xCu);
            vi7 = sAgeNext;
            vf18 = O::mul(vf18, O::splat(O::N(vf26), 3));
            vf17 = O::sel(vf17, vf16, 0x2u);                    // MOVE.z vf17, vf16
            vf17 = O::sel(vf17, O::add(vf12, vf22), 0xCu);      // (delay slot)
            lastCulled = vi12 > 0;
            if (vi12 > 0)
            {
                // 1bb0: culled sprite, all four XYZ slots get the unprojected corner
                vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
                havenStoreXyzw(vuData, dataSize, o + 2u, vf12);
                vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
                havenStoreXyzw(vuData, dataSize, o + 4u, vf12);
                vf24 = O::sel(vf24, havenNSub(vf24, vf24), 0xEu);
                havenStoreXyzw(vuData, dataSize, o + 6u, vf12);
                havenStoreXyzw(vuData, dataSize, o + 8u, vf12);
                continue;
            }
            vf21 = O::sel(vf21, havenNSub(vf16, vf22), 0xCu);
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf12 = O::sel(vf12, O::mul(vf12, qv), 0xEu);
            vf16 = O::sel(vf16, O::mul(vf16, qv), 0xEu);
            vf22 = O::sel(vf22, O::mul(vf17, qv), 0xEu);
            vf21 = O::sel(vf21, O::mul(vf21, qv), 0xEu);
            havenStoreXyzw(vuData, dataSize, o + 3u, vf25);
            auto clampXY = [&](__m128 v)
            {
                v = O::sel(v, _mm_max_ps(O::N(v), lo), 0xCu);
                return O::sel(v, _mm_min_ps(O::N(v), hi), 0xCu);
            };
            vf12 = clampXY(vf12);
            vf16 = clampXY(vf16);
            vf22 = clampXY(vf22);
            vf21 = clampXY(vf21);
            havenStoreXyzw(vuData, dataSize, o + 5u, vf27);
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xEu);
            vf16 = O::sel(vf16, vf22, 0x1u);                    // MOVE.w vf16, vf22
            vf16 = O::sel(vf16, O::ftoi(vf16, 1.0f), 0xEu);
            havenStoreXyzw(vuData, dataSize, o + 7u, vf28);
            vf22 = O::sel(vf22, O::ftoi(vf22, 1.0f), 0xEu);
            vf21 = O::sel(vf21, O::ftoi(vf21, 1.0f), 0xEu);
            havenStoreXyzw(vuData, dataSize, o + 0u, vf14);
            vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
            havenStoreXyzw(vuData, dataSize, o + 2u, vf12);
            vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
            havenStoreXyzw(vuData, dataSize, o + 8u, vf16);
            havenStoreXyzw(vuData, dataSize, o + 4u, vf21);
            havenStoreXyzw(vuData, dataSize, o + 6u, vf22);
        }
        havenSubmitGifMaybeNative(gs, memory, havenVuQPtr(vuData, dataSize, outTag), (1u + 9u * count) * 16u);
        static const int kRegs[] = {12, 15, 16, 17, 18, 19, 20, 21, 22, 24, 26, 29, 30};
        const __m128 vals[] = {vf12, vf15, vf16, vf17, vf18, vf19, vf20, vf21, vf22, vf24, vf26, vf29, vf30};
        for (int i = 0; i < 13; ++i)
            _mm_storeu_ps(s.vf[kRegs[i]], vals[i]);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[2] = static_cast<int32_t>(outTag);
        s.vi[3] = static_cast<int32_t>(top + 1u + 2u * count);
        s.vi[4] = static_cast<int32_t>(top);
        s.vi[5] = static_cast<int32_t>(outTag + 1u + 9u * count);
        s.vi[7] = vi7;
        s.vi[8] = s.vi[3];
        s.vi[9] = vi9;
        s.vi[10] = static_cast<int32_t>(count);
        s.vi[12] = vi12;
        s.pc = lastCulled ? 0x1be0u : 0x1b90u;
        s.ebit = true;
        return true;
    }

    inline __m128 havenNMsub(__m128 c, __m128 a, __m128 b)
    {
        return havenSseNorm(_mm_sub_ps(havenSseNorm(c), _mm_mul_ps(havenSseNorm(a), havenSseNorm(b))));
    }

    // -------------------------------------------------------------------------
    // Native renderer: 0020ad628000033c large particle sprites (3x3 grid, 26 output qwords per sprite),
    // entries 0x2bb8 (tag from q[top]) and 0x3020 / 0x30b0 (B 0x2bc8, tag = vf31 register).
    // Same particle motion / frame lerp as 0x1990; FSANDs read the SUB.w issued 4 cycles before
    // (reference flag-pipeline trace). Loads and stores keep the VU order (the look-ahead loads of the
    // next sprite come between the first stores).
    // -------------------------------------------------------------------------
    bool havenNativeRunTTBig(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory, bool loadTag)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        __m128 vf31 = loadTag ? havenLd(vuData, dataSize, top) : havenReg(s, 31);
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top), 4);
        const int32_t cnt = static_cast<int16_t>(w0 & 0xFFFFu) & s.vi[11];
        if (cnt <= 0 || (cnt & 1) != 0)
            return false;
        const uint32_t n = static_cast<uint32_t>(cnt) / 2u;
        const uint32_t outTag = top + static_cast<uint32_t>(cnt) + 1u;
        if (outTag + 1u + 26u * n > 1024u)
            return false;
        uint64_t tagLo = 0;
        {
            alignas(16) uint32_t t[4];
            _mm_store_ps(reinterpret_cast<float *>(t), vf31);
            tagLo = static_cast<uint64_t>(t[0]) | (static_cast<uint64_t>(t[1]) << 32);
        }
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (((tagLo >> 15) & 1u) == 0u || ((tagLo >> 58) & 3u) != 0u || nloop * (nreg ? nreg : 16u) != 26u * n)
            return false;

        const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf5 = havenReg(s, 5), vf6 = havenReg(s, 6), vf7 = havenReg(s, 7), vf9 = havenReg(s, 9);
        const __m128 vf22 = havenReg(s, 22), vf23 = havenReg(s, 23), vf24 = havenReg(s, 24), vf25 = havenReg(s, 25);
        const __m128 vf27 = havenReg(s, 27), vf28 = havenReg(s, 28), vf29 = havenReg(s, 29);
        const __m128 n6 = O::N(vf6), n22 = O::N(vf22), n25 = O::N(vf25);
        __m128 vf8 = havenReg(s, 8), vf10 = havenReg(s, 10), vf11 = havenReg(s, 11), vf12 = havenReg(s, 12);
        __m128 vf13 = havenReg(s, 13), vf14 = havenReg(s, 14), vf15 = havenReg(s, 15), vf16 = havenReg(s, 16);
        __m128 vf17 = havenReg(s, 17), vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20);
        __m128 vf21 = havenReg(s, 21), vf26 = havenReg(s, 26), vf30 = havenReg(s, 30);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        auto signW = [](__m128 r) { return (_mm_movemask_ps(r) & 8) ? 2 : 0; };
        auto st = [&](uint32_t qa, __m128 v) { havenStoreXyzw(vuData, dataSize, qa, v); };

        // 2bc8..2c40
        vf26 = havenLd(vuData, dataSize, top + 1u);
        vf18 = havenLd(vuData, dataSize, top + 2u);
        vf26 = O::sel(vf26, havenNSub(vf5, vf26), 0x1u);
        vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
        int32_t vi7 = signW(vf26);
        vf18 = O::mul(vf18, O::splat(O::N(vf26), 3));
        vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
        st(outTag, vf31);
        vf26 = O::sel(vf26, O::add(vf26, vf18), 0xEu);
        int32_t vi9 = 0, vi12 = 0;
        bool lastCulled = false;
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t e = outTag + 1u + 26u * (k + 1u); // vi5 after += 26; slots are e - 26 .. e - 1
            const uint32_t vi3 = top + 1u + 2u * (k + 1u);
            vf20 = O::sel(vf20, O::mul(vf5, O::splat(O::N(vf20), 3)), 0x4u);
            vi9 = static_cast<int16_t>(O::bits(vf17, 3) & 0xFFFFu);
            vf17 = O::sel(vf17, O::itof0(vf17), 0x1u);
            acc = O::mul(vf1, O::splat(O::N(vf26), 0));
            vf26 = O::sel(vf26, O::add(vf26, vf20), 0x4u);
            acc = O::madd(acc, vf3, O::splat(O::N(vf26), 2));
            vi9 = (vi9 & 63) * 2;
            vf17 = O::sel(vf17, havenNSub(vf18, vf17), 0x1u);
            acc = O::madd(acc, vf4, one);
            vf11 = havenLd(vuData, dataSize, 66u + static_cast<uint32_t>(vi9));
            vf18 = O::sel(vf18, havenNSub(vf7, vf18), 0x1u);
            vi12 = signW(vf18);
            vf10 = havenLd(vuData, dataSize, 64u + static_cast<uint32_t>(vi9));
            vf20 = O::sel(vf20, havenNSub(one, vf17), 0x1u);
            vf19 = havenLd(vuData, dataSize, 65u + static_cast<uint32_t>(vi9));
            vf16 = O::madd(acc, vf2, O::splat(O::N(vf26), 1));
            vf30 = havenLd(vuData, dataSize, 67u + static_cast<uint32_t>(vi9));
            const __m128 frac = O::splat(O::N(vf17), 3), w20 = O::splat(O::N(vf20), 3);
            acc = O::mul(vf11, frac);
            vf26 = havenLd(vuData, dataSize, vi3);
            vf15 = O::madd(acc, vf10, w20);
            st(e - 21u, vf10);
            vf12 = O::sel(vf12, havenNSub(vf22, O::splat(O::N(vf16), 3)), 0xCu);
            q = havenVu1Recip(O::lane(vf16, 3));
            st(e - 8u, vf10);
            vf8 = O::sel(vf8, havenNSub(vf16, O::splat(O::N(vf7), 2)), 0x1u);
            const int32_t sNear = signW(vf8);
            vf10 = O::sel(vf10, zero, 0x1u);                 // MR32.w vf10, vf0
            acc = O::sel(acc, O::mul(vf19, w20), 0xCu);
            vf18 = havenLd(vuData, dataSize, vi3 + 1u);
            vf19 = O::sel(vf19, O::madd(acc, vf30, frac), 0xCu);
            vi7 = vi12 + vi7;
            vf26 = O::sel(vf26, havenNSub(vf5, vf26), 0x1u);
            const int32_t sAgeNext = signW(vf26);
            vf12 = O::sel(vf12, vf16, 0x2u);                 // MOVE.z vf12, vf16
            vf12 = O::sel(vf12, O::mul(vf12, O::splat(n22, 2)), 0xCu);
            vi12 = sNear;
            st(e - 25u, vf10);
            vf11 = O::sel(vf11, O::add(zero, O::splat(O::N(vf15), 2)), 0x8u);
            const bool cull1 = vi7 > 0;
            vf11 = O::sel(vf11, O::add(zero, O::splat(O::N(vf15), 3)), 0x4u);
            vi7 = sAgeNext;
            bool culled = cull1;
            if (!cull1)
            {
                const bool cull2 = vi12 > 0;
                vf12 = O::sel(vf12, _mm_max_ps(O::N(vf12), zero), 0xCu);
                st(e - 12u, vf10);
                culled = cull2;
            }
            lastCulled = culled;
            if (culled)
            {
                // 0x3030
                vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
                vf18 = O::mul(vf18, O::splat(O::N(vf26), 3));
                static const uint32_t kSlots[] = {24, 22, 19, 16, 14, 11, 9, 6, 3, 1};
                for (uint32_t sl : kSlots)
                    st(e - sl, vf12);
                vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
                vf26 = O::sel(vf26, O::add(vf26, vf18), 0xEu);
                continue;
            }
            st(e - 18u, vf10);
            vf20 = O::sel(vf20, O::mul(vf11, vf9), 0xCu);
            st(e - 5u, vf10);
            acc = O::sel(acc, havenNSub(vf19, vf15), 0xCu);
            vf19 = O::sel(vf19, havenNMsub(acc, vf11, one), 0xCu);
            vf21 = O::sel(vf21, O::mul(vf19, vf9), 0xCu);
            vf20 = O::sel(vf20, O::mul(vf20, vf12), 0xCu);
            vf21 = O::sel(vf21, O::mul(vf21, vf12), 0xCu);
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf15 = O::sel(vf15, O::mul(vf16, qv), 0xEu);
            vf15 = O::sel(vf15, _mm_max_ps(O::N(vf15), O::splat(n6, 2)), 0xCu);
            vf15 = O::sel(vf15, _mm_min_ps(O::N(vf15), n6), 0xCu);
            acc = O::sel(acc, O::mul(vf15, vf24), 0xCu);
            vf15 = O::sel(vf15, vf22, 0x1u);                 // MOVE.w vf15, vf22
            vf13 = O::sel(vf13, O::madd(acc, vf23, one), 0xCu);
            vf15 = O::sel(vf15, O::ftoi(vf15, 1.0f), 0xEu);
            vf13 = O::sel(vf13, _mm_min_ps(O::N(vf13), n25), 0xCu);
            // six corners: (c1, c2) = (vf27.x, vf27.y), (vf27.z, vf27.w), (vf28.x, .y), (vf28.z, .w), (vf29.x, .y), (vf29.z, .w)
            auto corner = [&](__m128 c1, __m128 c2)
            {
                acc = O::sel(acc, O::mul(vf16, one), 0xCu);
                acc = O::sel(acc, O::madd(acc, vf11, c1), 0xCu);
                vf12 = O::sel(vf12, O::madd(acc, vf19, c2), 0xCu);
                vf12 = O::sel(vf12, O::mul(vf12, qv), 0xCu);
                vf12 = O::sel(vf12, _mm_max_ps(O::N(vf12), O::splat(n6, 2)), 0xCu);
                vf12 = O::sel(vf12, _mm_min_ps(O::N(vf12), n6), 0xCu);
                acc = O::sel(acc, O::mul(vf12, vf24), 0xCu);
                acc = O::sel(acc, havenNMsub(acc, vf20, c1), 0xCu);
                acc = O::sel(acc, havenNMsub(acc, vf21, c2), 0xCu);
                vf14 = O::sel(vf14, O::madd(acc, vf23, one), 0xCu);
            };
            const __m128 n27 = O::N(vf27), n28 = O::N(vf28), n29 = O::N(vf29);
            corner(O::splat(n27, 0), O::splat(n27, 1));
            vf12 = O::sel(vf12, O::splat(vf8, 0), 0x1u);      // MR32.w vf12, vf8
            vf12 = O::sel(vf12, vf15, 0x2u);                 // MOVE.z vf12, vf15
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            st(e - 24u, vf12);
            havenStoreXyz(vuData, dataSize, e - 1u, vf12);
            st(e - 26u, vf14);
            st(e - 2u, vf14);
            havenStoreW(vuData, dataSize, e - 1u, static_cast<int32_t>(O::bits(vf15, 3)));
            st(e - 19u, vf15);
            st(e - 6u, vf15);
            st(e - 20u, vf13);
            st(e - 7u, vf13);
            corner(O::splat(n27, 2), O::splat(n27, 3));
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            st(e - 22u, vf12);
            st(e - 23u, vf14);
            havenStoreW(vuData, dataSize, e - 11u, static_cast<int32_t>(O::bits(vf12, 3)));
            vf12 = O::sel(vf12, vf22, 0x1u);                 // MOVE.w vf12, vf22
            corner(O::splat(n28, 0), O::splat(n28, 1));
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            st(e - 16u, vf12);
            st(e - 17u, vf14);
            corner(O::splat(n28, 2), O::splat(n28, 3));
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            st(e - 14u, vf12);
            havenStoreXyz(vuData, dataSize, e - 11u, vf12);
            st(e - 15u, vf14);
            st(e - 13u, vf14);
            vf12 = O::sel(vf12, O::splat(vf8, 0), 0x1u);      // MR32.w vf12, vf8
            corner(O::splat(n29, 0), O::splat(n29, 1));
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            st(e - 9u, vf12);
            st(e - 10u, vf14);
            corner(O::splat(n29, 2), O::splat(n29, 3));
            vf12 = O::sel(vf12, vf22, 0x1u);                 // MOVE.w vf12, vf22
            vf12 = O::sel(vf12, O::ftoi(vf12, 1.0f), 0xCu);
            vf14 = O::sel(vf14, _mm_min_ps(O::N(vf14), n25), 0xCu);
            vf20 = O::sel(vf20, O::mul(vf26, O::splat(O::N(vf26), 3)), 0x1u);
            st(e - 3u, vf12);
            vf18 = O::mul(vf18, O::splat(O::N(vf26), 3));
            st(e - 4u, vf14);
            vf17 = O::sel(vf17, O::ftoi(vf18, 1.0f), 0x1u);
            vf26 = O::sel(vf26, O::add(vf26, vf18), 0xEu);
        }
        havenSubmitGifMaybeNative(gs, memory, havenVuQPtr(vuData, dataSize, outTag), (1u + 26u * n) * 16u);
        static const int kRegs[] = {8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 26, 30, 31};
        const __m128 vals[] = {vf8, vf10, vf11, vf12, vf13, vf14, vf15, vf16, vf17, vf18, vf19, vf20, vf21, vf26, vf30, vf31};
        for (int i = 0; i < 16; ++i)
            _mm_storeu_ps(s.vf[kRegs[i]], vals[i]);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[2] = static_cast<int32_t>(outTag);
        s.vi[3] = static_cast<int32_t>(top + 1u + static_cast<uint32_t>(cnt));
        s.vi[4] = static_cast<int32_t>(top);
        s.vi[5] = static_cast<int32_t>(outTag + 1u + 26u * n);
        s.vi[7] = vi7;
        s.vi[8] = s.vi[3];
        s.vi[9] = vi9;
        s.vi[10] = static_cast<int16_t>(w0 & 0xFFFFu);
        s.vi[12] = vi12;
        s.pc = lastCulled ? 0x30a0u : 0x3010u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 010004a28000033c point sprites (GS SPRITE: RGBAQ, UV, XYZ, UV, XYZ per sprite),
    // entries 0x1988 / 0x1990 and 0x1bf0 (B 0x1988). One input qword per sprite (pos, size scale).
    // Culling FMANDs (reference trace): 0x1a70 reads SUB.w vf9 (w < 1), 0x1ae8 SUB.xy vf11 - vf18,
    // 0x1b10 and 0x1b30 both read SUB.xy vf19 - vf11 (the 0x1b18 test is never seen), 0x1b58 SUB.xy vf13 - vf10.
    // -------------------------------------------------------------------------
    bool havenNativeRunPointSprites(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || top + 3u + static_cast<uint32_t>(count) > 1024u || top + 212u + 5u * static_cast<uint32_t>(count) > 1024u)
            return false;
        uint64_t tagLo = 0;
        std::memcpy(&tagLo, havenVuQPtr(vuData, dataSize, top + 210u), 8);
        if (((tagLo >> 58) & 3u) != 0u || ((tagLo >> 60) & 0xFu) != 5u)
            return false;
        const uint32_t n = static_cast<uint32_t>(count);
        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf7 = havenReg(s, 7), vf13 = havenReg(s, 13), vf14 = havenReg(s, 14), vf15 = havenReg(s, 15);
        const __m128 vf16 = havenReg(s, 16), vf18 = havenReg(s, 18), vf19 = havenReg(s, 19);
        __m128 vf9 = havenReg(s, 9), vf10 = havenReg(s, 10), vf11 = havenReg(s, 11), vf12 = havenReg(s, 12), vf17 = havenReg(s, 17);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        auto signs = [](__m128 r, int lanes) { return _mm_movemask_ps(r) & lanes; }; // lane bits x=1, y=2, w=8
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);
        uint32_t vi15 = top + 212u;
        int32_t vi4 = 0x8000;
        int32_t vi1 = 0;
        for (uint32_t k = 0; k < n; ++k)
        {
            vf9 = havenLd(vuData, dataSize, top + 3u + k);
            const __m128 p = O::N(vf9);
            vf17 = O::sel(vf17, O::mul(vf16, O::splat(p, 3)), 0xEu);
            vf17 = O::sel(vf17, vf16, 0x1u);                    // MOVE.w vf17, vf16
            acc = O::mul(vf4, one);
            acc = O::madd(acc, vf1, O::splat(p, 0));
            acc = O::madd(acc, vf2, O::splat(p, 1));
            vf10 = O::madd(acc, vf3, O::splat(p, 2));
            vf17 = O::ftoi(vf17, 1.0f);
            const __m128 rW = havenNSub(vf10, one);
            vf9 = O::sel(vf9, rW, 0x1u);
            q = havenVu1Recip(O::lane(vf10, 3));
            vi1 = signs(rW, 8) ? 16 : 0;
            vf11 = O::sel(vf11, O::add(vf10, vf7), 0xCu);       // delay slot of 0x1a78
            if (vi1 != 0)
                continue;
            vf10 = O::sel(vf10, havenNSub(vf10, vf7), 0xCu);
            vf11 = O::sel(vf11, vf10, 0x2u);                    // MOVE.z vf11, vf10
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf11 = O::sel(vf11, O::mul(vf11, qv), 0xEu);
            vf10 = O::sel(vf10, O::mul(vf10, qv), 0xEu);
            vf11 = O::sel(vf11, _mm_setzero_ps(), 0x1u);        // MR32.w vf11, vf0
            vf10 = O::sel(vf10, _mm_setzero_ps(), 0x1u);
            const __m128 t1 = havenNSub(vf11, vf18);
            vf12 = O::sel(vf12, t1, 0xCu);
            const int m1 = signs(t1, 3);
            const __m128 t2 = havenNSub(vf19, vf11);
            vf12 = O::sel(vf12, t2, 0xCu);
            vi1 = m1 ? 192 : 0;
            if (vi1 != 0)
                continue;
            const int m2 = signs(t2, 3);
            vf12 = O::sel(vf12, havenNSub(vf10, _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f)), 0xCu);
            vi1 = m2 ? 192 : 0;
            if (vi1 != 0)
                continue;
            // 0x1b30 sees the same SUB as 0x1b10: never taken here
            const __m128 t4 = havenNSub(vf13, vf10);
            vf12 = O::sel(vf12, t4, 0xCu);
            vi1 = signs(t4, 3) ? 192 : 0;
            vf10 = O::ftoi(vf10, 1.0f);                         // delay slot of 0x1b60
            havenStoreW(vuData, dataSize, vi15 + 2u, 0);
            if (vi1 != 0)
                continue;
            vf11 = O::ftoi(vf11, 1.0f);
            havenStoreW(vuData, dataSize, vi15 + 4u, 0);
            havenStoreXyzw(vuData, dataSize, vi15 + 0u, vf17);
            havenStoreXyz(vuData, dataSize, vi15 + 1u, vf14);
            havenStoreXyz(vuData, dataSize, vi15 + 2u, vf10);
            havenStoreXyz(vuData, dataSize, vi15 + 3u, vf15);
            havenStoreXyz(vuData, dataSize, vi15 + 4u, vf11);
            vi15 += 5u;
            vi4 += 1;
        }
        {
            uint8_t *t = havenVuQPtrMut(vuData, dataSize, top + 211u);
            const uint32_t v = static_cast<uint32_t>(static_cast<uint16_t>(vi4));
            std::memcpy(t, &v, 4);
        }
        havenSubmitGifMaybeNative(gs, memory, havenVuQPtr(vuData, dataSize, top + 211u), (vi15 - (top + 211u)) * 16u);
        _mm_storeu_ps(s.vf[9], vf9); _mm_storeu_ps(s.vf[10], vf10); _mm_storeu_ps(s.vf[11], vf11);
        _mm_storeu_ps(s.vf[12], vf12); _mm_storeu_ps(s.vf[17], vf17);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[1] = vi1;
        s.vi[2] = static_cast<int32_t>(top + 3u + n);
        s.vi[3] = s.vi[2];
        s.vi[4] = static_cast<int16_t>(vi4);
        s.vi[13] = static_cast<int32_t>(top);
        s.vi[14] = static_cast<int32_t>(top + 211u);
        s.vi[15] = static_cast<int32_t>(vi15);
        s.pc = 0x1be0u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 000002ff10031801 (image with entry 0x1800 -> 0x1860): strips with UV = normal.xy
    // (sphere-map style, (u*Q, v*Q, Q)), constant colour FTOI0(q19), 3 input qwords per vertex (third
    // unused). Unclipped 0x18b8..0x19a0; clipped 0x19b0..0x1c70 with prep 0x1c80 and the shared clipper
    // at 0x06e8 (fans clamp Z >= 0).
    // -------------------------------------------------------------------------
    bool havenNativeRunN1(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0 || count / 3 > 69)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 212u + 3u * n > 1024u || top + 3u + 3u * n + 3u > 1024u)
            return false;
        const bool clipped = s.vi[12] != 0;
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;
        const __m128 one = _mm_set1_ps(1.0f);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);
        const __m128 vf5 = O::ftoi(havenLd(vuData, dataSize, 19u), 1.0f);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26), vf27 = havenReg(s, 27);
        __m128 acc = _mm_loadu_ps(s.acc);
        float q = s.q;
        if (!clipped)
        {
            __m128 vf9 = havenReg(s, 9), vf10 = havenReg(s, 10), vf11 = havenReg(s, 11), vf12 = havenReg(s, 12);
            __m128 vf13 = havenReg(s, 13), vf7 = havenReg(s, 7);
            vf10 = O::sel(vf10, one, 0x2u); // MR32.z vf10, vf0
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint32_t qin = top + 3u + 3u * k, qout = top + 212u + 3u * k;
                const __m128 vf6 = havenLd(vuData, dataSize, qin);
                const __m128 vf8 = havenLd(vuData, dataSize, qin + 1u);
                const __m128 p = O::N(vf6);
                acc = O::mul(vf4, one);
                acc = O::madd(acc, vf2, O::splat(p, 1));
                acc = O::madd(acc, vf3, O::splat(p, 2));
                vf7 = O::madd(acc, vf1, O::splat(p, 0));
                vf9 = O::sel(vf9, O::itof(vf8, 4096.0f), 0x3u);
                q = havenVu1Recip(O::lane(vf7, 3));
                acc = O::sel(acc, O::mul(vf24, O::splat(p, 3)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf9), 2)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(vf9), 3)), 0xEu);
                vf9 = O::sel(vf9, O::madd(acc, vf27, one), 0xEu);
                const __m128 vf14 = O::mul(vf7, one);
                vf10 = O::sel(vf10, O::mul(vf9, one), 0xCu);
                const __m128 qv = _mm_set1_ps(havenNorm(q));
                vf11 = O::sel(vf11, O::mul(vf10, qv), 0xEu);
                vf12 = O::mul(vf14, qv);
                vf13 = O::sel(vf13, O::ftoi(vf12, 1.0f), 0xEu);
                vf13 = O::sel(vf13, vf6, 0x1u); // LQ.w vf13, pos
                havenStoreXyz(vuData, dataSize, qout + 0u, vf11);
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf5);
                havenStoreXyzw(vuData, dataSize, qout + 2u, vf13);
            }
            havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
            _mm_storeu_ps(s.vf[5], vf5); _mm_storeu_ps(s.vf[7], vf7); _mm_storeu_ps(s.vf[9], vf9);
            _mm_storeu_ps(s.vf[10], vf10); _mm_storeu_ps(s.vf[11], vf11); _mm_storeu_ps(s.vf[12], vf12);
            _mm_storeu_ps(s.vf[13], vf13);
            _mm_storeu_ps(s.acc, acc);
            s.q = q;
            s.vi[2] = static_cast<int16_t>(top + 3u + 3u * n);
            s.vi[3] = s.vi[2];
            s.vi[13] = static_cast<int32_t>(top);
            s.vi[14] = static_cast<int32_t>(top + 211u);
            s.vi[15] = static_cast<int32_t>(top + 212u + 3u * n);
            s.pc = 0x19a0u;
            s.ebit = true;
            return true;
        }

        // ---- clipped (0x19b0..0x1c70) ----
        const __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        const bool clipDirect = directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);
        uint32_t clipReg = s.clip & 0xFFFFFFu;
        __m128 vf7 = havenReg(s, 7), vf8 = havenReg(s, 8), vf9 = havenReg(s, 9), vf31 = havenReg(s, 31);
        int32_t vi8 = s.vi[8];
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 3u * k, qout = top + 212u + 3u * k;
            const __m128 vf6 = havenLd(vuData, dataSize, qin);
            const __m128 p = O::N(vf6);
            acc = O::mul(vf21, one);
            acc = O::madd(acc, vf19, O::splat(p, 1));
            acc = O::madd(acc, vf20, O::splat(p, 2));
            const __m128 vf11 = O::madd(acc, vf18, O::splat(p, 0));
            acc = O::mul(vf1, O::splat(p, 0));
            vi8 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu) & 1;
            acc = O::madd(acc, vf2, O::splat(p, 1));
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 24u), havenVuQPtr(vuData, dataSize, 25u), 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, 25u), havenVuQPtr(vuData, dataSize, 26u), 16);
            clipReg = ((clipReg << 6) | havenClipFlags(vf11)) & 0xFFFFFFu;
            acc = O::madd(acc, vf3, O::splat(p, 2));
            vf7 = O::madd(acc, vf4, one);
            vf8 = havenLd(vuData, dataSize, qin + 1u);
            vf8 = O::sel(vf8, O::itof(vf8, 4096.0f), 0x3u);
            acc = O::sel(acc, O::mul(vf24, O::splat(p, 3)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf8), 2)), 0xEu);
            acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(vf8), 3)), 0xCu);
            vf8 = O::sel(vf8, O::madd(acc, vf27, one), 0xCu);
            vf8 = O::sel(vf8, one, 0x2u); // MR32.z vf8, vf0
            havenStoreXyzw(vuData, dataSize, 26u, vf11);
            if (vi8 == 0 && (clipReg & 0x3FFFFu) != 0u)
            {
                vi8 = 1;
                if (!havenClipAllOutside(clipReg))
                {
                    // 0x1c80: the three vertices (newest at q38), colour ITOF0(vf5), attribute (normal.xy, 1, -)
                    vf31 = O::itof0(vf5);
                    vf9 = O::sel(vf9, one, 0x2u); // MR32.z vf9, vf0
                    for (int i = 3; i >= 1; --i)
                    {
                        const uint32_t qv = qin - 3u * static_cast<uint32_t>(3 - i);
                        const uint32_t qo = 30u + 4u * static_cast<uint32_t>(i - 1);
                        const __m128 pp = O::N(havenLd(vuData, dataSize, qv));
                        acc = O::mul(vf4, one);
                        acc = O::madd(acc, vf2, O::splat(pp, 1));
                        acc = O::madd(acc, vf3, O::splat(pp, 2));
                        const __m128 pv7 = O::madd(acc, vf1, O::splat(pp, 0));
                        __m128 u8 = havenLd(vuData, dataSize, qv + 1u);
                        u8 = O::sel(u8, O::itof(u8, 4096.0f), 0x3u);
                        acc = O::sel(acc, O::mul(vf24, O::splat(pp, 3)), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(u8), 2)), 0xEu);
                        acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(u8), 3)), 0xCu);
                        vf9 = O::sel(vf9, O::madd(acc, vf27, one), 0xCu);
                        havenStoreXyzw(vuData, dataSize, qo + 0u, pv7);
                        havenStoreXyzw(vuData, dataSize, qo + 2u, vf31);
                        std::memcpy(havenVuQPtrMut(vuData, dataSize, qo + 3u), havenVuQPtr(vuData, dataSize, 23u + static_cast<uint32_t>(i)), 16);
                        havenStoreXyzw(vuData, dataSize, qo + 1u, vf9);
                    }
                    HavenClipVert poly[8];
                    for (int j = 0; j < 3; ++j)
                    {
                        const uint32_t qo = 30u + 4u * static_cast<uint32_t>(j);
                        poly[j].vp = O::N(havenLd(vuData, dataSize, qo + 0u));
                        poly[j].uv = O::N(havenLd(vuData, dataSize, qo + 1u));
                        poly[j].rgba = O::N(havenLd(vuData, dataSize, qo + 2u));
                        poly[j].clip = O::N(havenLd(vuData, dataSize, qo + 3u));
                    }
                    const int nPoly = havenClipPolygon5Planes(poly, clipReg & 0x3FFFFu);
                    if (nPoly >= 3)
                        havenEmitClipFan(gs, memory, vuData, dataSize, poly, nPoly, clipDirect, true, false, 0.0f);
                    clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 25u))) & 0xFFFFFFu;
                    clipReg = ((clipReg << 6) | havenClipFlags(havenLd(vuData, dataSize, 26u))) & 0xFFFFFFu;
                }
            }
            // 0x1be8: strip vertex
            q = havenVu1Recip(O::lane(vf7, 3));
            vf31 = vf5;
            vi8 = static_cast<int16_t>(0 - vi8);
            havenStoreXyzw(vuData, dataSize, qout + 1u, vf31);
            const __m128 qv = _mm_set1_ps(havenNorm(q));
            vf7 = O::mul(vf7, qv);
            havenStoreW(vuData, dataSize, qout + 2u, vi8);
            vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);
            vf7 = O::ftoi(vf7, 1.0f);
            havenStoreXyz(vuData, dataSize, qout + 0u, vf8);
            havenStoreXyz(vuData, dataSize, qout + 2u, vf7);
        }
        havenLitKick(gs, memory, vuData, dataSize, top + 211u, n, directGs, tagLo);
        s.clip = clipReg;
        _mm_storeu_ps(s.vf[5], vf5); _mm_storeu_ps(s.vf[7], vf7); _mm_storeu_ps(s.vf[8], vf8);
        _mm_storeu_ps(s.vf[9], vf9); _mm_storeu_ps(s.vf[31], vf31);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[8] = vi8;
        s.vi[14] = static_cast<int32_t>(top + 211u);
        s.vi[15] = 256;
        s.pc = 0x1c70u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Shared VU1 Morph-Target / Blendshape Delta Adder: 0x0060 (B 0x12f8..0x13e0)
    // Adds delta[57..vi1-2].xyz * weight (q[100 + q[56].x].x) onto q[top + delta.w].xyz.
    // -------------------------------------------------------------------------
    bool havenNativeRunMorph0060(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        auto readI16 = [&](uint32_t q, uint32_t lane) -> int32_t
        {
            uint32_t v = 0;
            std::memcpy(&v, havenVuQPtr(vuData, dataSize, q) + lane * 4u, 4);
            return static_cast<int16_t>(v & 0xFFFFu);
        };
        int32_t vi1 = readI16(56u, 0u);
        float wRaw = 0.0f;
        std::memcpy(&wRaw, havenVuQPtr(vuData, dataSize, static_cast<uint32_t>(100 + vi1) & 0x3FFu), 4);
        int32_t vi3 = static_cast<int16_t>(readI16(99u, 0u) - vi1);
        const float wNorm = havenNorm(havenNorm(wRaw) + 0.0f); // ADD.x vf6, vf6, vf0
        const int32_t fmand = (wNorm == 0.0f) ? 8 : 0;         // FMAND vi3, vi2 (vi2 = 8 = Z_x)
        if (vi3 <= 0)
        {
            s.vf[6][0] = wNorm;
            s.vi[1] = vi1;
            s.vi[2] = 8;
            s.vi[3] = fmand;
            s.pc = 0x13e0u;
            s.ebit = true;
            return true;
        }
        vi1 = readI16(56u, 1u); // 1350: ILW.y vi1, 56(vi0) (delay slot of 1348 IBEQ)
        if (fmand == 8)
        {
            s.vf[6][0] = wNorm;
            s.vi[1] = vi1;
            s.vi[2] = 8;
            s.vi[3] = 8;
            s.pc = 0x13e0u;
            s.ebit = true;
            return true;
        }
        const uint32_t top = s.top & 0x3FFu;
        if (vi1 == 0)
        {
            s.vf[6][0] = wNorm;
            s.vi[1] = 0;
            s.vi[2] = 8;
            s.vi[3] = 0;
            s.vi[4] = 57;
            s.vi[13] = static_cast<int32_t>(top);
            s.pc = 0x13e0u;
            s.ebit = true;
            return true;
        }
        if (vi1 < 59 || vi1 > 500)
            return false; // unusual count: let emulator handle

        const __m128 wVec = _mm_set1_ps(wNorm);
        __m128 vf7 = havenReg(s, 7), vf8 = havenReg(s, 8), vf9 = havenReg(s, 9), vf10 = havenReg(s, 10);
        int32_t vi4 = 57;
        int32_t vi6 = static_cast<int16_t>(readI16(57u, 3u) + static_cast<int32_t>(top));
        int32_t vi7 = s.vi[7];
        vf8 = O::sel(vf8, havenLd(vuData, dataSize, static_cast<uint32_t>(vi6) & 0x3FFu), 0xEu);
        vf7 = O::sel(vf7, havenLd(vuData, dataSize, 57u), 0xEu);
        vi4 = 58;
        vf10 = O::sel(vf10, O::mul(vf7, wVec), 0xEu);
        do
        {
            vi7 = vi6;
            const uint32_t curQ = static_cast<uint32_t>(vi4) & 0x3FFu;
            vi6 = static_cast<int16_t>(readI16(curQ, 3u) + static_cast<int32_t>(top));
            vf9 = O::sel(vf9, O::add(vf8, vf10), 0xEu);
            vf7 = O::sel(vf7, havenLd(vuData, dataSize, curQ), 0xEu);
            vi4 = static_cast<int16_t>(vi4 + 1);
            vf8 = O::sel(vf8, havenLd(vuData, dataSize, static_cast<uint32_t>(vi6) & 0x3FFu), 0xEu);
            vf10 = O::sel(vf10, O::mul(vf7, wVec), 0xEu);
            havenStoreXyz(vuData, dataSize, static_cast<uint32_t>(vi7) & 0x3FFu, vf9);
        } while (vi4 != vi1);

        s.vf[6][0] = wNorm;
        _mm_storeu_ps(s.vf[7], vf7);
        _mm_storeu_ps(s.vf[8], vf8);
        _mm_storeu_ps(s.vf[9], vf9);
        _mm_storeu_ps(s.vf[10], vf10);
        s.vi[1] = vi1;
        s.vi[2] = 8;
        s.vi[3] = 0;
        s.vi[4] = vi4;
        s.vi[6] = vi6;
        s.vi[7] = vi7;
        s.vi[13] = static_cast<int32_t>(top);
        s.pc = 0x13e0u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Multi-Bone (up to 4+4 bones) Skinned Renderers with Vertex Cache:
    //   kE6 = false -> 000002ff10031801 (N1 skinned sphere-map, 0x1810 / 0x2170 / 0x22c0)
    //   kE6 = true  -> 01e609c88000033c (E6 skinned env-map,    0x1810 / 0x2cc8 / 0x2e18)
    // Supports both vi12 == 0 (unclipped) and vi12 != 0 (clip-check ADC), and direct GL batches.
    // -------------------------------------------------------------------------
    template <bool kE6>
    bool havenNativeRunMultiBoneSkinned(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize,
                                        GS &gs, PS2Memory *memory, bool entry)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const bool clipped = s.vi[12] != 0;
        if (!entry && s.vi[11] != 0)
            return false;
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 4) != 0 || count / 4 > 52)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 4);
        if (top + 211u + 3u * n > 1024u || top + 3u + 4u * n + 7u > 1024u)
            return false;
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn();
        uint64_t tagLo = 0;
        if (directGs && !havenLitTagOk(vuData, dataSize, top + 210u, n, tagLo))
            return false;

        // Pre-validate that every non-cached vertex has bone group 1 count > 0 before mutating VU1 memory.
        {
            const int32_t mask6 = entry ? 7 : s.vi[6];
            int32_t nextCache = 0;
            for (uint32_t k = 0; k < n; ++k)
            {
                const uint32_t qin = top + 3u + 4u * k;
                if (nextCache == 0)
                {
                    uint32_t w7y = 0;
                    std::memcpy(&w7y, havenVuQPtr(vuData, dataSize, qin + 1u) + 4u, 4);
                    if ((static_cast<int16_t>(w7y & 0xFFFFu) & mask6) == 0)
                        return false;
                }
                uint32_t w6w = 0;
                std::memcpy(&w6w, havenVuQPtr(vuData, dataSize, qin + 4u) + 12u, 4);
                nextCache = static_cast<int16_t>(w6w & 0xFFFFu) & 255;
            }
        }

        const __m128 one = _mm_set1_ps(1.0f);
        __m128 acc = _mm_loadu_ps(s.acc);
        if (entry)
        {
            const __m128 q19 = havenLd(vuData, dataSize, 19u);
            s.i = 255.0f;
            if constexpr (kE6)
            {
                _mm_storeu_ps(s.vf[5], q19);
                _mm_storeu_ps(s.vf[28], O::sel(havenReg(s, 28), havenLd(vuData, dataSize, 20u), 0xEu));
                const __m128 q21 = havenLd(vuData, dataSize, 21u);
                _mm_storeu_ps(s.vf[29], q21);
                __m128 v30 = havenReg(s, 30);
                v30 = O::sel(v30, O::add(_mm_setzero_ps(), O::splat(q21, 2)), 0x8u); // ADDz.x vf30, vf0, vf29z
                v30 = O::sel(v30, O::add(_mm_setzero_ps(), O::splat(q21, 3)), 0x4u); // ADDw.y vf30, vf0, vf29w
                _mm_storeu_ps(s.vf[30], v30);
            }
            else
            {
                _mm_storeu_ps(s.vf[5], O::ftoi(q19, 1.0f));
            }
            _mm_storeu_ps(s.vf[9], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
            s.vi[6] = 7;
            s.vi[9] = 255;
            s.vi[10] = 0;
            s.vi[11] = 0;
        }

        const float iReg = havenNorm(s.i);
        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf5 = havenReg(s, 5);
        const __m128 vf18 = havenReg(s, 18), vf19 = havenReg(s, 19), vf20 = havenReg(s, 20), vf21 = havenReg(s, 21);
        const __m128 vf24 = havenReg(s, 24), vf25 = havenReg(s, 25), vf26 = havenReg(s, 26), vf27 = havenReg(s, 27);
        const __m128 vf28 = havenReg(s, 28), vf29 = havenReg(s, 29), vf30 = havenReg(s, 30);
        const int32_t vi6 = s.vi[6];
        int32_t vi4 = s.vi[4];
        int32_t vi7 = s.vi[7];
        int32_t vi8 = s.vi[8];
        int32_t vi10 = s.vi[10];
        int32_t vi11 = s.vi[11];
        float q = s.q;
        uint32_t clipReg = s.clip & 0xFFFFFFu;
        __m128 vf6 = havenReg(s, 6), vf7 = havenReg(s, 7);
        __m128 vf8 = havenReg(s, 8), vf9 = havenReg(s, 9), vf10 = havenReg(s, 10), vf11 = havenReg(s, 11);
        __m128 vf12 = havenReg(s, 12), vf13 = havenReg(s, 13), vf14 = havenReg(s, 14), vf15 = havenReg(s, 15);
        __m128 vf16 = havenReg(s, 16), vf17 = havenReg(s, 17);
        const uint32_t vi14 = top + 210u;
        bool lastCached = false;

        vf6 = havenLd(vuData, dataSize, top + 3u);
        vf7 = havenLd(vuData, dataSize, top + 4u);

        auto skinGroup = [&](__m128 &wReg, int32_t cnt)
        {
            int32_t bReg = static_cast<int16_t>(O::bits(wReg, 0) & 0xFFFFu);
            do
            {
                const uint32_t b = static_cast<uint32_t>(bReg & vi6);
                vf9  = havenLd(vuData, dataSize, 24u + b);
                vf10 = havenLd(vuData, dataSize, 32u + b);
                vf11 = havenLd(vuData, dataSize, 40u + b);
                vf12 = havenLd(vuData, dataSize, 48u + b);
                vf8  = O::sel(vf8, O::mul(vf6, O::splat(O::N(vf16), 0)), 0xEu);
                vf16 = O::mr32(vf16);
                acc  = O::sel(acc, O::mul(vf15, one), 0xEu);
                acc  = O::sel(acc, O::madd(acc, vf9,  O::splat(O::N(vf8), 0)), 0xEu);
                acc  = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf8), 1)), 0xEu);
                acc  = O::sel(acc, O::madd(acc, vf11, O::splat(O::N(vf8), 2)), 0xEu);
                vf15 = O::sel(vf15, O::madd(acc, vf12, O::splat(O::N(vf16), 3)), 0xEu);
                cnt = static_cast<int16_t>(cnt - 1);
                bReg = static_cast<int16_t>(O::bits(wReg, 1) & 0xFFFFu);
                wReg = O::mr32(wReg);
            } while (cnt != 0);
        };

        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 3u + 4u * k;
            const uint32_t qout = vi14 + 1u + 3u * k;
            vf15 = O::sel(vf15, _mm_setzero_ps(), 0xEu); // ADD.xyz vf15, vf0, vf0
            vf13 = havenLd(vuData, dataSize, qin + 2u);  // delay slot of IBNE vi11, vi0
            if (vi11 != 0)
            {
                const int32_t idx = static_cast<int16_t>(vi11 - 1);
                vi7 = static_cast<int16_t>(static_cast<int32_t>(vi14) + 3 * idx);
                const uint32_t src = static_cast<uint32_t>(vi7) & 0x3FFu;
                if (clipped)
                {
                    const uint32_t cAddr = static_cast<uint32_t>(static_cast<int32_t>(top) + 4 * idx + 3) & 0x3FFu;
                    const __m128 c = havenLd(vuData, dataSize, cAddr);
                    clipReg = ((clipReg << 6) | havenClipFlags(c)) & 0xFFFFFFu;
                    if ((clipReg & 0x3FFFFu) != 0u)
                        vi10 = 1;
                }
                vf8 = havenLd(vuData, dataSize, src + 1u);
                vf9 = havenLd(vuData, dataSize, src + 2u);
                vf10 = havenLd(vuData, dataSize, src + 3u);
                vi8 = static_cast<int16_t>(O::bits(vf7, 3) & 0xFFFFu) & vi6;
                vi8 = static_cast<int16_t>(0 - vi8);
                vi8 = static_cast<int16_t>(vi8 - vi10);
                vi10 = 0;
                havenStoreXyzw(vuData, dataSize, qout + 0u, vf8);
                havenStoreXyzw(vuData, dataSize, qout + 1u, vf9);
                havenStoreXyz(vuData, dataSize, qout + 2u, vf10);
                havenStoreW(vuData, dataSize, qout + 2u, vi8);
                vf6 = havenLd(vuData, dataSize, qin + 4u);
                vi11 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu) & 255;
                vf7 = havenLd(vuData, dataSize, qin + 5u);
                lastCached = true;
            }
            else
            {
                const uint32_t b0 = static_cast<uint32_t>(static_cast<int16_t>(O::bits(vf13, 0) & 0xFFFFu) & vi6);
                vf9  = havenLd(vuData, dataSize, 24u + b0);
                vf10 = havenLd(vuData, dataSize, 32u + b0);
                vf11 = havenLd(vuData, dataSize, 40u + b0);
                vf16 = O::ftoi(vf13, 32768.0f);
                const int32_t cnt1 = static_cast<int16_t>(O::bits(vf7, 1) & 0xFFFFu) & vi6;
                acc = O::sel(acc, O::mul(vf9, O::splat(O::N(vf6), 3)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf10, O::splat(O::N(vf7), 2)), 0xEu);
                vf16 = O::itof(vf16, 32768.0f);
                vf14 = O::sel(vf14, O::madd(acc, vf11, O::splat(O::N(vf7), 3)), 0xEu);
                vf17 = havenLd(vuData, dataSize, qin + 3u);
                skinGroup(vf13, cnt1);

                // Transform normal into env/sphere-map space + optional second 4-bone group
                vf16 = O::ftoi(vf17, 32768.0f);
                const int32_t cnt2 = static_cast<int16_t>(O::bits(vf7, 2) & 0xFFFFu) & vi6;
                acc = O::sel(acc, O::mul(vf24, O::splat(O::N(vf14), 0)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf25, O::splat(O::N(vf14), 1)), 0xEu);
                acc = O::sel(acc, O::madd(acc, vf26, O::splat(O::N(vf14), 2)), 0xEu);
                vf14 = O::sel(vf14, O::madd(acc, vf27, one), 0xEu);
                vf16 = O::itof(vf16, 32768.0f); // delay slot of IBEQ vi9, vi0
                if (cnt2 != 0)
                    skinGroup(vf17, cnt2);

                if (clipped)
                {
                    vi4 = static_cast<int16_t>(vi4 - 1);
                    acc = O::mul(vf18, O::splat(O::N(vf15), 0));
                    acc = O::madd(acc, vf19, O::splat(O::N(vf15), 1));
                    acc = O::madd(acc, vf20, O::splat(O::N(vf15), 2));
                    vf8 = O::madd(acc, vf21, one);
                    clipReg = ((clipReg << 6) | havenClipFlags(vf8)) & 0xFFFFFFu;
                    havenStoreXyzw(vuData, dataSize, qin, vf8);
                    if ((clipReg & 0x3FFFFu) != 0u)
                        vi10 = 1;
                }

                vi8 = static_cast<int16_t>(O::bits(vf7, 3) & 0xFFFFu) & vi6;
                acc = O::mul(vf4, one);
                vf7 = O::sel(vf7, one, 0x2u); // MR32.z vf7, vf0
                acc = O::madd(acc, vf2, O::splat(O::N(vf15), 1));
                acc = O::madd(acc, vf3, O::splat(O::N(vf15), 2));
                vf8 = O::madd(acc, vf1, O::splat(O::N(vf15), 0));
                vi8 = static_cast<int16_t>(0 - vi8);
                vi8 = static_cast<int16_t>(vi8 - vi10);
                vi10 = 0;
                q = havenVu1Recip(O::lane(vf8, 3));
                const __m128 qv = _mm_set1_ps(havenNorm(q));
                havenStoreW(vuData, dataSize, qout + 2u, vi8);

                if constexpr (kE6)
                {
                    vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);
                    vf9 = O::mul(vf5, one);
                    acc = O::sel(acc, O::mul(vf8, vf29), 0xCu);
                    acc = O::sel(acc, O::madd(acc, vf28, one), 0xCu);
                    vf7 = O::sel(vf7, O::madd(acc, vf14, O::splat(O::N(vf28), 2)), 0xCu);
                    vf7 = O::sel(vf7, O::minv(vf7, vf30), 0xCu);
                    vf7 = O::sel(vf7, O::mul(vf7, qv), 0xEu);
                    vf8 = O::sel(vf8, O::ftoi(vf8, 1.0f), 0xEu);
                    vf9 = O::ftoi(vf9, 1.0f);
                    havenStoreXyz(vuData, dataSize, qout + 0u, vf7);
                    havenStoreXyzw(vuData, dataSize, qout + 1u, vf9);
                    havenStoreXyz(vuData, dataSize, qout + 2u, vf8);
                }
                else
                {
                    vf7 = O::sel(vf7, O::mul(vf14, one), 0xCu);
                    vf8 = O::sel(vf8, O::mul(vf8, qv), 0xEu);
                    vf7 = O::sel(vf7, O::mul(vf7, qv), 0xEu);
                    const __m128 vf9t = O::mul(vf5, one);
                    vf9 = O::ftoi(O::sel(vf9t, O::mins(vf9t, iReg), 0xEu), 1.0f);
                    vf8 = O::sel(vf8, O::ftoi(vf8, 1.0f), 0xEu);
                    havenStoreXyz(vuData, dataSize, qout + 0u, vf7);
                    havenStoreXyzw(vuData, dataSize, qout + 1u, vf5);
                    havenStoreXyz(vuData, dataSize, qout + 2u, vf8);
                }

                vf6 = havenLd(vuData, dataSize, qin + 4u);
                vi11 = static_cast<int16_t>(O::bits(vf6, 3) & 0xFFFFu) & 255;
                vf7 = havenLd(vuData, dataSize, qin + 5u);
                lastCached = false;
            }
        }

        havenLitKick(gs, memory, vuData, dataSize, vi14, n, directGs, tagLo);

        _mm_storeu_ps(s.vf[6], vf6);
        _mm_storeu_ps(s.vf[7], vf7);
        _mm_storeu_ps(s.vf[8], vf8);
        _mm_storeu_ps(s.vf[9], vf9);
        _mm_storeu_ps(s.vf[10], vf10);
        _mm_storeu_ps(s.vf[11], vf11);
        _mm_storeu_ps(s.vf[12], vf12);
        _mm_storeu_ps(s.vf[13], vf13);
        _mm_storeu_ps(s.vf[14], vf14);
        _mm_storeu_ps(s.vf[15], vf15);
        _mm_storeu_ps(s.vf[16], vf16);
        _mm_storeu_ps(s.vf[17], vf17);
        _mm_storeu_ps(s.acc, acc);
        s.q = q;
        s.vi[2] = static_cast<int16_t>(top + 3u + 4u * n);
        s.vi[3] = s.vi[2];
        s.vi[4] = vi4;
        s.vi[7] = vi7;
        s.vi[8] = vi8;
        s.vi[9] = 255;
        s.vi[10] = vi10;
        s.vi[11] = 0; // delay slot of XGKICK [E]
        s.vi[13] = static_cast<int32_t>(top);
        s.vi[14] = static_cast<int32_t>(vi14);
        s.vi[15] = static_cast<int32_t>(vi14 + 1u + 3u * n);
        s.clip = clipReg;
        if constexpr (kE6)
            s.pc = lastCached ? 0x2e18u : 0x2cc8u;
        else
            s.pc = lastCached ? 0x22c0u : 0x2170u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native setup 0x0050 (0x1210..0x12f0) on 01e021bf81e703bc:
    // Computes camera scale vf12.x and camera-right unit vector vf15.xyz.
    // -------------------------------------------------------------------------
    bool havenNativeRunSetup0050(VU1Interpreter &vu, const uint8_t *vuData, uint32_t dataSize)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const __m128 vf5 = havenReg(s, 5), vf6 = havenReg(s, 6), vf7 = havenReg(s, 7);
        const __m128 vf13 = havenLd(vuData, dataSize, 22u);
        __m128 acc = O::mul(vf5, vf5);
        acc = O::madd(acc, vf6, vf6);
        __m128 vf12 = O::madd(acc, vf7, vf7);
        const float sumSq = havenNorm(havenNorm(O::lane(vf12, 0) + O::lane(vf12, 1)) + O::lane(vf12, 2));
        const float pSqrt = havenNorm(std::sqrt(std::max(0.0f, sumSq)));
        const float scale = havenNorm(pSqrt * 0.5773502588272095f);

        const float rx = havenNorm(havenNorm(O::lane(vf5, 0) * O::lane(vf13, 0)) + havenNorm(O::lane(vf5, 2) * O::lane(vf13, 2)));
        const float ry = havenNorm(havenNorm(O::lane(vf6, 0) * O::lane(vf13, 0)) + havenNorm(O::lane(vf6, 2) * O::lane(vf13, 2)));
        const float rz = havenNorm(havenNorm(O::lane(vf7, 0) * O::lane(vf13, 0)) + havenNorm(O::lane(vf7, 2) * O::lane(vf13, 2)));
        const float rlenSq = havenNorm(havenNorm(havenNorm(rx * rx) + havenNorm(ry * ry)) + havenNorm(rz * rz));
        const float invLen = (rlenSq > 0.0f) ? havenNorm(1.0f / std::sqrt(rlenSq)) : 0.0f;

        s.vf[12][0] = scale;
        s.vf[13][0] = O::lane(vf13, 0); s.vf[13][1] = O::lane(vf13, 1); s.vf[13][2] = O::lane(vf13, 2);
        s.vf[15][0] = havenNorm(rx * invLen);
        s.vf[15][1] = havenNorm(ry * invLen);
        s.vf[15][2] = havenNorm(rz * invLen);
        s.vf[30][0] = rx; s.vf[30][1] = ry; s.vf[30][2] = rz; s.vf[30][3] = invLen;
        s.p = invLen;
        s.pc = 0x12e0u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 01e021bf81e703bc entry 0x1820 (0x1e00..0x2118)
    // Screen-space 2-corner sprites (5 qwords/sprite: RGBA, ST(0,0,1), XYZ0, ST(1,1,1), XYZ1).
    // -------------------------------------------------------------------------
    bool havenNativeRunMain1820(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        if (s.vi[12] != 0)
            return false; // rare clipped path: let fast engine handle
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 1u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 65u + 5u * n > 1024u || top + 4u + 3u * n > 1024u)
            return false;

        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 q22 = havenLd(vuData, dataSize, 22u);
        const float sScale = havenNorm(s.vf[12][0]);
        const float sx = havenNorm(havenNorm(O::lane(q22, 1)) * sScale);
        const float sy = havenNorm(havenNorm(O::lane(q22, 3)) * sScale);
        const __m128 vf21 = _mm_set_ps(O::lane(q22, 3), O::lane(q22, 2), sy, sx);
        const __m128 vf8 = _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f);
        const __m128 vf9 = _mm_set_ps(0.0f, 1.0f, 1.0f, 1.0f);
        const __m128 one = _mm_set1_ps(1.0f);

        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 64u), havenVuQPtr(vuData, dataSize, top + 0u), 16);
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 4u + 3u * k;
            const uint32_t qout = top + 65u + 5u * k;
            const __m128 pos = O::N(havenLd(vuData, dataSize, qin + 0u));
            const __m128 szRaw = O::N(havenLd(vuData, dataSize, qin + 1u));
            const __m128 col = havenLd(vuData, dataSize, qin + 2u);

            __m128 acc = O::mul(vf4, one);
            acc = O::madd(acc, vf1, O::splat(pos, 0));
            acc = O::madd(acc, vf2, O::splat(pos, 1));
            const __m128 v10 = O::madd(acc, vf3, O::splat(pos, 2));

            const float qVal = havenVu1Recip(O::lane(v10, 3));
            const __m128 qVec = _mm_set1_ps(havenNorm(qVal));
            const __m128 halfSz = O::sel(_mm_setzero_ps(), O::mul(szRaw, vf21), 0xCu);
            const __m128 c0 = O::mul(O::add(v10, halfSz), qVec);
            const __m128 c1 = O::mul(O::sub(v10, halfSz), qVec);
            const __m128i i0 = havenSseFtoi0(c0);
            const __m128i i1 = havenSseFtoi0(c1);

            alignas(16) uint32_t a0[4], a1[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(a0), i0);
            _mm_store_si128(reinterpret_cast<__m128i *>(a1), i1);
            a0[3] = 0u; a1[3] = 0u;

            havenStoreXyzw(vuData, dataSize, qout + 0u, col);
            havenStoreXyzw(vuData, dataSize, qout + 1u, vf8);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, qout + 2u), a0, 16);
            havenStoreXyzw(vuData, dataSize, qout + 3u, vf9);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, qout + 4u), a1, 16);
        }

        havenNativeSubmitGif(gs, memory, havenVuQPtr(vuData, dataSize, top + 64u), (1u + 5u * n) * 16u);
        s.pc = 0x1f68u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 01e021bf81e703bc entry 0x1830 (0x2120..0x2368)
    // Cylindrical 3D billboard quads (12 qwords/quad = 4 strip vertices).
    // -------------------------------------------------------------------------
    bool havenNativeRunMain1830(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        if (s.vi[12] != 0)
            return false; // rare clipped path: let fast engine handle
        const uint32_t top = s.top & 0x3FFu;
        uint32_t w0 = 0;
        std::memcpy(&w0, havenVuQPtr(vuData, dataSize, top + 1u), 4);
        const int32_t count = static_cast<int16_t>(w0 & 0xFFFFu);
        if (count <= 0 || (count % 3) != 0)
            return false;
        const uint32_t n = static_cast<uint32_t>(count / 3);
        if (top + 35u + 12u * n > 1024u || top + 4u + 3u * n > 1024u)
            return false;

        const __m128 vf1 = havenReg(s, 1), vf2 = havenReg(s, 2), vf3 = havenReg(s, 3), vf4 = havenReg(s, 4);
        const __m128 vf15 = havenReg(s, 15);
        const __m128 one = _mm_set1_ps(1.0f);
        const __m128 st0 = _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f); // vf8: (0,0,1,0)
        const __m128 st1 = _mm_set_ps(0.0f, 1.0f, 0.0f, 1.0f); // vf13: (1,0,1,0)
        const __m128 st2 = _mm_set_ps(0.0f, 1.0f, 1.0f, 0.0f); // vf14: (0,1,1,0)
        const __m128 st3 = _mm_set_ps(0.0f, 1.0f, 1.0f, 1.0f); // vf9: (1,1,1,0)

        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 34u), havenVuQPtr(vuData, dataSize, top + 0u), 16);
        auto xform = [&](__m128 p) -> __m128
        {
            p = O::N(p);
            __m128 acc = O::mul(vf4, one);
            acc = O::madd(acc, vf1, O::splat(p, 0));
            acc = O::madd(acc, vf2, O::splat(p, 1));
            return O::madd(acc, vf3, O::splat(p, 2));
        };
        auto emitVert = [&](uint32_t qout, __m128 hPos, __m128 st, __m128 col, uint32_t adcW)
        {
            const float qv = havenVu1Recip(O::lane(hPos, 3));
            const __m128 qVec = _mm_set1_ps(havenNorm(qv));
            const __m128 stq = O::mul(st, qVec);
            const __m128i xyzI = havenSseFtoi0(O::mul(hPos, qVec));
            alignas(16) uint32_t xyzArr[4];
            _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
            xyzArr[3] = adcW;
            havenStoreXyz(vuData, dataSize, qout + 0u, stq);
            std::memset(havenVuQPtrMut(vuData, dataSize, qout + 0u) + 12, 0, 4);
            havenStoreXyzw(vuData, dataSize, qout + 1u, col);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, qout + 2u), xyzArr, 16);
        };

        __m128 vf10 = _mm_setzero_ps();
        for (uint32_t k = 0; k < n; ++k)
        {
            const uint32_t qin = top + 4u + 3u * k;
            const uint32_t qout = top + 35u + 12u * k;
            const __m128 center = O::N(havenLd(vuData, dataSize, qin + 0u));
            const __m128 sz = O::N(havenLd(vuData, dataSize, qin + 1u));
            const __m128 col = havenLd(vuData, dataSize, qin + 2u);
            const __m128 halfW = O::splat(sz, 0);
            if (k == 0u)
                vf10 = O::sel(vf10, O::mul(vf15, halfW), 0xEu);
            else
                vf10 = O::sel(vf10, O::mul(vf15, halfW), 0xAu); // MULx.xz on k >= 1

            __m128 p0 = center, p1 = center, p2 = center, p3 = center;
            const uint32_t xzMask = (k == 0u) ? 0xEu : 0xAu;
            p0 = O::sel(p0, O::sub(p0, vf10), xzMask);
            p0 = O::sel(p0, O::add(p0, sz), 0x4u);
            p1 = O::sel(p1, O::add(p1, vf10), xzMask);
            p1 = O::sel(p1, O::add(p1, sz), 0x4u);
            p2 = O::sel(p2, O::sub(p2, vf10), 0xEu);
            p2 = O::sel(p2, O::sub(p2, sz), 0x4u);
            p3 = O::sel(p3, O::add(p3, vf10), 0xEu);
            p3 = O::sel(p3, O::sub(p3, sz), 0x4u);

            emitVert(qout + 0u, xform(p0), st0, col, 32768u);
            emitVert(qout + 3u, xform(p1), st1, col, 32768u);
            emitVert(qout + 6u, xform(p2), st2, col, 0u);
            emitVert(qout + 9u, xform(p3), st3, col, 0u);
        }

        havenNativeSubmitGif(gs, memory, havenVuQPtr(vuData, dataSize, top + 34u), (1u + 12u * n) * 16u);
        s.pc = 0x2370u;
        s.ebit = true;
        return true;
    }

    // -------------------------------------------------------------------------
    // Native renderer: 000002ff100868a5 (hash 49f5758328482cf0) entries 0x1800 & 0x1810
    // Shadow volume extrusion + front/back face coloring + cap strip + clipped draw (0x2978).
    // -------------------------------------------------------------------------
    template <bool kIs1810>
    bool havenNativeRunShadowVol(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
    {
        using O = HavenLitOps;
        VU1State &s = HV(m_state);
        const uint32_t top = s.top & 0x3FFu;
        if (top + 176u >= 1024u)
            return false;
        uint32_t wM = 0;
        std::memcpy(&wM, havenVuQPtr(vuData, dataSize, top + 175u), 4);
        const int32_t M = static_cast<int16_t>(wM & 0xFFFFu);
        if (M < 3 || M > 30 || top + 176u + static_cast<uint32_t>(M) > 1024u)
            return false;

        const __m128 vf30 = O::N(havenLd(vuData, dataSize, top + 165u));
        const __m128 vf24 = O::N(havenLd(vuData, dataSize, top + 166u));
        const __m128 vf25 = O::N(havenLd(vuData, dataSize, top + 167u));
        const __m128 vf26 = O::N(havenLd(vuData, dataSize, top + 168u));
        const __m128 vf27 = O::N(havenLd(vuData, dataSize, top + 169u));
        const __m128 vf31 = O::N(havenLd(vuData, dataSize, top + 170u));
        const __m128 vf12 = O::N(havenLd(vuData, dataSize, top + 171u));
        const __m128 vf13 = O::add(O::N(havenLd(vuData, dataSize, top + 172u)), vf12);
        const __m128 vf14 = O::add(O::N(havenLd(vuData, dataSize, top + 173u)), vf12);
        const __m128 vf15in = O::add(O::N(havenLd(vuData, dataSize, top + 174u)), vf12);

        const __m128 one = _mm_set1_ps(1.0f);
        auto xform24 = [&](__m128 p) -> __m128
        {
            p = O::N(p);
            __m128 a = O::mul(vf27, one);
            a = O::madd(a, vf24, O::splat(p, 0));
            a = O::madd(a, vf25, O::splat(p, 1));
            return O::madd(a, vf26, O::splat(p, 2));
        };
        const __m128 vf5 = xform24(vf12);
        const __m128 vf6 = O::sub(xform24(vf13), vf5);
        const __m128 vf7 = O::sub(xform24(vf14), vf5);
        const __m128 vf8 = O::sub(xform24(vf15in), vf5);

        auto cross3 = [&](__m128 a, __m128 b) -> __m128
        {
            const float ax = O::lane(a, 0), ay = O::lane(a, 1), az = O::lane(a, 2);
            const float bx = O::lane(b, 0), by = O::lane(b, 1), bz = O::lane(b, 2);
            const float cx = havenNorm(havenNorm(ay * bz) - havenNorm(by * az));
            const float cy = havenNorm(havenNorm(az * bx) - havenNorm(bz * ax));
            const float cz = havenNorm(havenNorm(ax * by) - havenNorm(bx * ay));
            return _mm_set_ps(0.0f, cz, cy, cx);
        };
        auto rlen3 = [&](__m128 v) -> float
        {
            const float x = O::lane(v, 0), y = O::lane(v, 1), z = O::lane(v, 2);
            const float d = havenNorm(havenNorm(havenNorm(x * x) + havenNorm(y * y)) + havenNorm(z * z));
            return d > 0.0f ? havenNorm(1.0f / std::sqrt(d)) : 0.0f;
        };
        auto dot3 = [&](__m128 a, __m128 b) -> float
        {
            const float p0 = havenNorm(O::lane(a, 0) * O::lane(b, 0));
            const float p1 = havenNorm(O::lane(a, 1) * O::lane(b, 1));
            const float p2 = havenNorm(O::lane(a, 2) * O::lane(b, 2));
            return havenNorm(havenNorm(p0 + p1) + p2);
        };

        const float maxY = O::lane(vf30, 3);
        const float minY = O::lane(vf31, 3);

        if constexpr (!kIs1810)
        {
            __m128 vf9 = cross3(vf6, vf31);
            vf9 = O::mul(vf9, _mm_set1_ps(rlen3(vf9)));
            __m128 vf10 = O::mul(vf6, _mm_set1_ps(rlen3(vf6)));
            const float tx = dot3(vf9, vf7);
            const float ty = dot3(vf9, vf8);
            const float len = havenNorm(std::sqrt(std::max(0.0f, havenNorm(havenNorm(tx * tx) + havenNorm(ty * ty)))));
            vf10 = O::mul(vf10, _mm_set1_ps(len));
            vf9 = O::mul(vf9, _mm_set1_ps(len));

            for (int32_t i = 0; i < M; ++i)
            {
                const __m128 pt = O::N(havenLd(vuData, dataSize, top + 176u + static_cast<uint32_t>(i)));
                __m128 a = O::mul(vf5, one);
                a = O::madd(a, vf6, O::splat(pt, 0));
                a = O::madd(a, vf10, O::splat(pt, 1));
                a = O::madd(a, vf9, O::splat(pt, 2));
                __m128 vTop = O::madd(a, vf9, O::splat(pt, 3));
                __m128 vBot = O::add(vTop, vf31);
                alignas(16) float tf[4], bf[4];
                _mm_store_ps(tf, vTop); _mm_store_ps(bf, vBot);
                if (tf[1] > maxY) tf[1] = maxY;
                if (bf[1] < minY) bf[1] = minY;
                const uint32_t wBits = (i == 0) ? 32768u : 0u;
                std::memcpy(&tf[3], &wBits, 4);
                std::memcpy(&bf[3], &wBits, 4);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 3u + 6u * static_cast<uint32_t>(i)), tf, 16);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 6u + 6u * static_cast<uint32_t>(i)), bf, 16);
            }
        }
        else
        {
            const float r6 = rlen3(vf6), r7 = rlen3(vf7), r8 = rlen3(vf8);
            const __m128 b15 = _mm_set_ps(0.0f, havenNorm(O::lane(vf8, 0) * r8), havenNorm(O::lane(vf7, 0) * r7), havenNorm(O::lane(vf6, 0) * r6));
            const __m128 b16 = _mm_set_ps(0.0f, havenNorm(O::lane(vf8, 1) * r8), havenNorm(O::lane(vf7, 1) * r7), havenNorm(O::lane(vf6, 1) * r6));
            const __m128 b17 = _mm_set_ps(0.0f, havenNorm(O::lane(vf8, 2) * r8), havenNorm(O::lane(vf7, 2) * r7), havenNorm(O::lane(vf6, 2) * r6));
            for (int32_t i = 0; i < M; ++i)
            {
                const __m128 pt = O::N(havenLd(vuData, dataSize, top + 176u + static_cast<uint32_t>(i)));
                __m128 a = O::mul(b15, O::splat(pt, 0));
                a = O::madd(a, b16, O::splat(pt, 1));
                const __m128 v10 = O::madd(a, b17, O::splat(pt, 2));
                __m128 a2 = O::mul(vf6, O::splat(v10, 0));
                a2 = O::madd(a2, vf7, O::splat(v10, 1));
                a2 = O::madd(a2, vf8, O::splat(v10, 2));
                __m128 vTop = O::madd(a2, vf5, one);
                __m128 vBot = O::add(vTop, vf31);
                alignas(16) float tf[4], bf[4];
                _mm_store_ps(tf, vTop); _mm_store_ps(bf, vBot);
                if (tf[1] > maxY) tf[1] = maxY;
                if (bf[1] < minY) bf[1] = minY;
                const uint32_t wBits = (i == 0) ? 32768u : 0u;
                std::memcpy(&tf[3], &wBits, 4);
                std::memcpy(&bf[3], &wBits, 4);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 3u + 6u * static_cast<uint32_t>(i)), tf, 16);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 6u + 6u * static_cast<uint32_t>(i)), bf, 16);
            }
        }

        // Shared tail (0x2488..0x2798): update header counts, color side quads, build cap strip
        const uint32_t K = static_cast<uint32_t>(M - 1);
        uint32_t tagW0 = 0, cntW0 = 0;
        std::memcpy(&tagW0, havenVuQPtr(vuData, dataSize, top + 210u), 4);
        std::memcpy(&cntW0, havenVuQPtr(vuData, dataSize, top + 2u), 4);
        tagW0 = (tagW0 & 0xFFFF0000u) | ((tagW0 + K) & 0xFFFFu);
        cntW0 = (cntW0 & 0xFFFF0000u) | ((cntW0 + 3u * K) & 0xFFFFu);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 210u), &tagW0, 4);
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 2u), &cntW0, 4);

        const uint32_t colDark[4] = {1u, 1u, 1u, 255u};
        const uint32_t colBright[4] = {128u, 128u, 128u, 255u};
        for (uint32_t i = 0; i < K; ++i)
        {
            const uint32_t baseQ = top + 3u + 6u * i;
            const __m128 v0 = O::N(havenLd(vuData, dataSize, baseQ + 0u));
            const __m128 v1 = O::N(havenLd(vuData, dataSize, baseQ + 6u));
            const __m128 v2 = O::N(havenLd(vuData, dataSize, baseQ + 9u));
            const float d = dot3(O::sub(v0, vf30), cross3(O::sub(v1, v0), O::sub(v2, v0)));
            const uint32_t *col = std::signbit(d) ? colBright : colDark;
            std::memcpy(havenVuQPtrMut(vuData, dataSize, baseQ + 8u), col, 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, baseQ + 11u), col, 16);
        }

        // Cap face normal & zigzag strip
        {
            const uint32_t vi5Start = top + 3u;
            const __m128 v0 = O::N(havenLd(vuData, dataSize, vi5Start + 0u));
            const __m128 v1 = O::N(havenLd(vuData, dataSize, vi5Start + 6u));
            const __m128 v2 = O::N(havenLd(vuData, dataSize, vi5Start + 12u));
            const float d = dot3(O::sub(v0, vf30), cross3(O::sub(v1, v0), O::sub(v2, v0)));
            const uint32_t *capCol = std::signbit(d) ? colDark : colBright;

            uint32_t vi5 = vi5Start;
            uint32_t vi9 = vi5Start + 6u * K + 6u;
            uint32_t vi10 = vi5Start + 6u * K - 6u;
            // First 2 cap vertices (both get .w = 0x8000 from q[vi5Start].w)
            std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9), havenVuQPtr(vuData, dataSize, vi5), 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9 + 2u), capCol, 16);
            vi9 += 3u; vi5 += 6u;

            uint8_t v2pos[16];
            std::memcpy(v2pos, havenVuQPtr(vuData, dataSize, vi10), 12);
            std::memcpy(v2pos + 12, havenVuQPtr(vuData, dataSize, vi5Start) + 12, 4);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9), v2pos, 16);
            std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9 + 2u), capCol, 16);
            vi9 += 3u; vi10 -= 6u;

            for (int guard = 0; guard < 64; ++guard)
            {
                std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9), havenVuQPtr(vuData, dataSize, vi5), 16);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9 + 2u), capCol, 16);
                vi9 += 3u;
                if (vi5 == vi10)
                    break;
                vi5 += 6u;
                std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9), havenVuQPtr(vuData, dataSize, vi10), 16);
                std::memcpy(havenVuQPtrMut(vuData, dataSize, vi9 + 2u), capCol, 16);
                vi9 += 3u;
                const bool done = (vi5 == vi10);
                vi10 -= 6u;
                if (done)
                    break;
            }
        }

        // Clipped strip draw (0x27a0 -> 0x2978..0x2cb0)
        const uint32_t count = cntW0 & 0xFFFFu;
        if (count < 9u || (count % 3u) != 0u || count > 204u)
            return false;
        const uint32_t nVerts = count / 3u;
        if (top + 212u + 3u * nVerts > 1024u)
            return false;
        std::memcpy(havenVuQPtrMut(vuData, dataSize, top + 211u), havenVuQPtr(vuData, dataSize, top + 210u), 16);

        uint64_t tagLo = 0, tagHi = 0;
        std::memcpy(&tagLo, havenVuQPtr(vuData, dataSize, top + 210u), 8);
        std::memcpy(&tagHi, havenVuQPtr(vuData, dataSize, top + 210u) + 8, 8);
        const bool directGs = (memory != nullptr) && havenNativeDirectGsOn() &&
                              (((tagLo >> 15) & 1u) != 0u) && (((tagLo >> 58) & 3u) == 0u) &&
                              (((tagLo >> 60) & 0xFu) == 3u) && (tagHi == 0x512ull) &&
                              ((tagLo & 0x7FFFu) == nVerts);

        const __m128 m1 = havenSseNorm(_mm_loadu_ps(s.vf[1]));
        const __m128 m2 = havenSseNorm(_mm_loadu_ps(s.vf[2]));
        const __m128 m3 = havenSseNorm(_mm_loadu_ps(s.vf[3]));
        const __m128 m4 = havenSseNorm(_mm_loadu_ps(s.vf[4]));
        const __m128 c1 = havenSseNorm(_mm_loadu_ps(s.vf[18]));
        const __m128 c2 = havenSseNorm(_mm_loadu_ps(s.vf[19]));
        const __m128 c3 = havenSseNorm(_mm_loadu_ps(s.vf[20]));
        const __m128 c4 = havenSseNorm(_mm_loadu_ps(s.vf[21]));
        const __m128 uvScale = _mm_set1_ps(1.0f / 4096.0f);

        uint64_t clipTagLo = 0, clipTagHi = 0;
        std::memcpy(&clipTagLo, havenVuQPtr(vuData, dataSize, 86u), 8);
        std::memcpy(&clipTagHi, havenVuQPtr(vuData, dataSize, 86u) + 8, 8);
        const bool clipDirect = directGs && (((clipTagLo >> 58) & 3u) == 0u) && (((clipTagLo >> 60) & 0xFu) == 3u) && (clipTagHi == 0x512ull);

        alignas(16) uint8_t pkt[(1u + 68u * 3u) * 16u];
        alignas(16) uint8_t natPkt[sizeof(HavenNativePacketHeader) + 68u * sizeof(HavenNativeVertex)];
        HavenNativeVertex *natVerts = reinterpret_cast<HavenNativeVertex *>(natPkt + sizeof(HavenNativePacketHeader));
        auto packNativeVert = [](HavenNativeVertex &nv, const float stq[4], const uint32_t col[4], const uint32_t xyz[4], uint32_t adc)
        {
            nv.x = static_cast<float>(static_cast<uint16_t>(xyz[0] & 0xFFFFu)) * (1.0f / 16.0f);
            nv.y = static_cast<float>(static_cast<uint16_t>(xyz[1] & 0xFFFFu)) * (1.0f / 16.0f);
            nv.z = static_cast<double>(static_cast<float>(xyz[2]));
            nv.s = stq[0]; nv.t = stq[1]; nv.q = stq[2];
            nv.rgba = (col[0] & 0xFFu) | ((col[1] & 0xFFu) << 8) | ((col[2] & 0xFFu) << 16) | ((col[3] & 0xFFu) << 24);
            nv.u = 0u; nv.v = 0u; nv.fog = 0u;
            nv.adc = adc ? 1u : 0u;
            nv.pad = 0u;
        };
        if (directGs)
        {
            HavenNativePacketHeader hdr{};
            hdr.magic0 = kHavenNativeMagic0;
            hdr.magic1 = kHavenNativeMagic1;
            hdr.primReg = static_cast<uint32_t>((tagLo >> 47) & 0x7FFu);
            hdr.vertexCount = static_cast<uint16_t>(nVerts);
            hdr.pre = ((tagLo >> 46) & 1u) ? 1u : 0u;
            hdr.flags = 0u;
            std::memcpy(natPkt, &hdr, sizeof(hdr));
        }
        else
        {
            std::memcpy(pkt, havenVuQPtr(vuData, dataSize, top + 210u), 16);
        }

        __m128 histClip[3]{}, histVp[3]{}, histUv[3]{};
        uint32_t clipReg = s.clip;

        for (uint32_t k = 0; k < nVerts; ++k)
        {
            const uint32_t qIn = top + 3u + 3u * k;
            const uint8_t *pPos = havenVuQPtr(vuData, dataSize, qIn + 0u);
            const uint8_t *pUv  = havenVuQPtr(vuData, dataSize, qIn + 1u);
            const uint8_t *pCol = havenVuQPtr(vuData, dataSize, qIn + 2u);

            const __m128 pos = havenSseNorm(_mm_loadu_ps(reinterpret_cast<const float *>(pPos)));
            const __m128 cPos = havenTransformPos_4231(c1, c2, c3, c4, pos);
            const __m128 hPos = havenTransformPos_1234(m1, m2, m3, m4, pos);
            const __m128 hPosClip = havenTransformPos_4231(m1, m2, m3, m4, pos);

            const __m128i uvI = _mm_loadu_si128(reinterpret_cast<const __m128i *>(pUv));
            alignas(16) float uvF[4];
            _mm_store_ps(uvF, havenSseNorm(_mm_mul_ps(_mm_cvtepi32_ps(uvI), uvScale)));
            uvF[2] = 1.0f; uvF[3] = 0.0f;
            const __m128 uvVec = _mm_load_ps(uvF);

            uint32_t posW = 0u;
            std::memcpy(&posW, pPos + 12, 4);
            uint32_t adc = (posW & 0x8000u) ? 1u : 0u;

            histClip[0] = histClip[1]; histClip[1] = histClip[2]; histClip[2] = cPos;
            histVp[0]   = histVp[1];   histVp[1]   = histVp[2];   histVp[2]   = hPosClip;
            histUv[0]   = histUv[1];   histUv[1]   = histUv[2];   histUv[2]   = uvVec;

            const uint32_t cFlags = havenClipFlags(cPos);
            clipReg = ((clipReg << 6) | cFlags) & 0xFFFFFFu;

            if (adc == 0u)
            {
                const uint32_t triBits = clipReg & 0x3FFFFu;
                if (triBits != 0u)
                {
                    adc = 1u;
                    const uint32_t c0b = (triBits >> 12) & 0x3Fu;
                    const uint32_t c1b = (triBits >> 6)  & 0x3Fu;
                    const uint32_t c2b = (triBits >> 0)  & 0x3Fu;
                    if ((c0b & c1b & c2b) == 0u)
                    {
                        const __m128i ci = _mm_loadu_si128(reinterpret_cast<const __m128i *>(pCol));
                        const __m128 colF = havenSseNorm(_mm_cvtepi32_ps(ci));
                        HavenClipVert poly[8];
                        for (int j = 0; j < 3; ++j)
                        {
                            poly[j].vp = histVp[j];
                            poly[j].uv = histUv[j];
                            poly[j].rgba = colF; // 0x2b98 loads 0(vi3) for all 3 vertices
                            poly[j].clip = histClip[j];
                        }
                        const int nPoly = havenClipPolygon5Planes(poly, triBits);
                        if (nPoly >= 3)
                        {
                            alignas(16) uint8_t fanPkt[(1u + 8u * 3u) * 16u];
                            alignas(16) uint8_t natFanPkt[sizeof(HavenNativePacketHeader) + 8u * sizeof(HavenNativeVertex)];
                            HavenNativeVertex *natFanVerts = reinterpret_cast<HavenNativeVertex *>(natFanPkt + sizeof(HavenNativePacketHeader));
                            if (clipDirect)
                            {
                                HavenNativePacketHeader fhdr{};
                                fhdr.magic0 = kHavenNativeMagic0;
                                fhdr.magic1 = kHavenNativeMagic1;
                                fhdr.primReg = static_cast<uint32_t>((clipTagLo >> 47) & 0x7FFu);
                                fhdr.vertexCount = static_cast<uint16_t>(nPoly);
                                fhdr.pre = ((clipTagLo >> 46) & 1u) ? 1u : 0u;
                                fhdr.flags = 0u;
                                std::memcpy(natFanPkt, &fhdr, sizeof(fhdr));
                            }
                            else
                            {
                                const uint64_t fanLo = (clipTagLo & ~0xFFFFull) | static_cast<uint64_t>(nPoly | 0x8000u);
                                std::memcpy(fanPkt, &fanLo, 8);
                                std::memcpy(fanPkt + 8, &clipTagHi, 8);
                            }
                            for (int j = 0; j < nPoly; ++j)
                            {
                                const float qv = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(poly[j].vp, poly[j].vp, 0xFF)));
                                const __m128 qVec = _mm_set1_ps(qv);
                                alignas(16) float stqOut[4];
                                _mm_store_ps(stqOut, havenSseNorm(_mm_mul_ps(poly[j].uv, qVec)));
                                stqOut[2] = qv; stqOut[3] = 0.0f;
                                alignas(16) float hqF[4];
                                _mm_store_ps(hqF, havenSseNorm(_mm_mul_ps(poly[j].vp, qVec)));
                                if (hqF[2] < 0.0f) hqF[2] = 0.0f;
                                const __m128i xyzI = havenSseFtoi0(_mm_load_ps(hqF));
                                const __m128i colI = havenSseFtoi0(poly[j].rgba);
                                if (clipDirect)
                                {
                                    alignas(16) uint32_t xyzArr[4], colArr[4];
                                    _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
                                    _mm_store_si128(reinterpret_cast<__m128i *>(colArr), colI);
                                    packNativeVert(natFanVerts[j], stqOut, colArr, xyzArr, 0u);
                                }
                                else
                                {
                                    uint8_t *fd = fanPkt + (1u + 3u * static_cast<uint32_t>(j)) * 16u;
                                    std::memcpy(fd + 0, stqOut, 16);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(fd + 16), colI);
                                    _mm_storeu_si128(reinterpret_cast<__m128i *>(fd + 32), xyzI);
                                    const uint32_t zW = 0u;
                                    std::memcpy(fd + 44, &zW, 4);
                                }
                            }
                            if (clipDirect)
                                havenNativeSubmitGif(gs, memory, natFanPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + static_cast<uint32_t>(nPoly) * sizeof(HavenNativeVertex)));
                            else
                                havenNativeSubmitGif(gs, memory, fanPkt, (1u + 3u * static_cast<uint32_t>(nPoly)) * 16u);
                        }
                    }
                }
            }

            const float qVal = havenVu1Recip(_mm_cvtss_f32(_mm_shuffle_ps(hPos, hPos, 0xFF)));
            const __m128 qVec = _mm_set1_ps(qVal);
            alignas(16) float stqOut[4];
            _mm_store_ps(stqOut, havenSseNorm(_mm_mul_ps(uvVec, qVec)));
            stqOut[2] = qVal; stqOut[3] = 0.0f;
            const __m128i xyzI = havenSseFtoi0(havenSseNorm(_mm_mul_ps(hPos, qVec)));
            const uint32_t adcW = adc ? 0xFFFFu : 0u; // ISUB vi8, vi0, vi8 -> -1 (0xFFFF) when adc=1

            if (directGs)
            {
                alignas(16) uint32_t xyzArr[4], colArr[4];
                _mm_store_si128(reinterpret_cast<__m128i *>(xyzArr), xyzI);
                std::memcpy(colArr, pCol, 16);
                packNativeVert(natVerts[k], stqOut, colArr, xyzArr, adc);
            }
            else
            {
                uint8_t *dst = pkt + (1u + 3u * k) * 16u;
                std::memcpy(dst + 0, stqOut, 16);
                std::memcpy(dst + 16, pCol, 16);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 32), xyzI);
                std::memcpy(dst + 44, &adcW, 4);
            }
        }

        if (directGs)
            havenNativeSubmitGif(gs, memory, natPkt, static_cast<uint32_t>(sizeof(HavenNativePacketHeader) + nVerts * sizeof(HavenNativeVertex)));
        else
            havenNativeSubmitGif(gs, memory, pkt, (1u + 3u * nVerts) * 16u);

        s.clip = clipReg;
        s.pc = 0x2b90u;
        s.ebit = true;
        return true;
    }

#include "haven_vu1_terrain.inl" // haven-local: terrain renderer 000002ff082972f9

    // Entry point called at the start of havenRunFast (before compiled/rt blocks).
    // Returns true if handled natively (caller should finish profiling and return).
    bool havenTryNativeVu1(VU1Interpreter &vu, HavenFastState &st,
                           uint8_t *vuData, uint32_t dataSize,
                           GS &gs, PS2Memory *memory, uint32_t nativeFlags)
    {
        if (nativeFlags == 0u || !havenNativeOn())
            return false;
        VU1State &s = HV(m_state);
        if (s.branchPending || s.haltAfterDelaySlot || s.dBitEnabled || s.tBitEnabled)
            return false;
        if (dataSize < 16384u || (dataSize & (dataSize - 1u)) != 0u)
            return false;

        const uint32_t pc = s.pc;
        if ((nativeFlags & kHavenNativeTerrain) && pc == 0x0000u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunTerrain(vu, vuData, dataSize, gs, memory);
        }
        if (nativeFlags & kHavenNativeSetup)
        {
            if (pc == 0x0000u || pc == 0x0010u)
            {
                havenSeqSettle(vu, st);
                return havenNativeRunSetup(vu, vuData, dataSize, pc == 0x0010u);
            }
            // Trivial MSCNT resume stubs right after setup E-bits (NOP [E] | MOVE vf0, vf0)
            if (pc == 0x0238u || pc == 0x0338u || pc == 0x0360u ||
                pc == 0x05b0u || pc == 0x06b0u || pc == 0x06d8u)
            {
                havenSeqSettle(vu, st);
                s.pc = pc + 16u;
                s.ebit = true;
                return true;
            }
        }
        if ((nativeFlags & kHavenNativeLit) && pc == 0x1800u && s.vi[12] != 0 &&
            (nativeFlags & (kHavenNativeSetup | kHavenNativeClip)) == (kHavenNativeSetup | kHavenNativeClip))
        {
            // static lit strip, clipped: 0x19e0..0x1cd0 + prep 0x1ce0 are the same code as 01c8c8be's clipped path
            havenSeqSettle(vu, st);
            const bool ok = havenNativeRunC6(vu, vuData, dataSize, gs, memory, true);
            if (ok)
                s.pc = 0x1cd0u;
            return ok;
        }
        if ((nativeFlags & kHavenNativeLit) && pc == 0x1800u && s.vi[12] == 0)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunLitStatic(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeSkin) && (pc == 0x1810u || pc == 0x20b8u || pc == 0x2210u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunLitSkinned(vu, vuData, dataSize, gs, memory, pc == 0x1810u);
        }
        if ((nativeFlags & kHavenNativeMorph0060) && pc == 0x0060u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunMorph0060(vu, vuData, dataSize);
        }
        if ((nativeFlags & kHavenNativeN1Skin) && (pc == 0x1810u || pc == 0x2170u || pc == 0x22c0u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunMultiBoneSkinned<false>(vu, vuData, dataSize, gs, memory, pc == 0x1810u);
        }
        if ((nativeFlags & kHavenNativeE6Skin) && (pc == 0x1810u || pc == 0x2cc8u || pc == 0x2e18u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunMultiBoneSkinned<true>(vu, vuData, dataSize, gs, memory, pc == 0x1810u);
        }
        if ((nativeFlags & kHavenNativeN1) && pc == 0x1800u &&
            (s.vi[12] == 0 || (nativeFlags & (kHavenNativeSetup | kHavenNativeClip)) == (kHavenNativeSetup | kHavenNativeClip)))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunN1(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativePoint) && (pc == 0x1988u || pc == 0x1990u || pc == 0x1bf0u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunPointSprites(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeTTBig) && (pc == 0x2bb8u || pc == 0x3020u || pc == 0x30b0u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunTTBig(vu, vuData, dataSize, gs, memory, pc == 0x2bb8u);
        }
        if ((nativeFlags & kHavenNativeTT) && (pc == 0x1990u || pc == 0x1ba0u || pc == 0x1bf0u))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunTTSprites(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeSetup0050) && pc == 0x0050u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunSetup0050(vu, vuData, dataSize);
        }
        if ((nativeFlags & kHavenNativeSetup0050) && pc == 0x12e8u)
        {
            havenSeqSettle(vu, st);
            s.pc = 0x12f8u;
            s.ebit = true;
            return true;
        }
        if ((nativeFlags & kHavenNativeMain1820) && pc == 0x1820u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunMain1820(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeMain1830) && pc == 0x1830u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunMain1830(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeE6A9) && pc == 0x1800u && s.vi[12] == 0)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunE6<true>(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeShadowVol) && (pc == 0x1800u || pc == 0x1810u) &&
            (nativeFlags & (kHavenNativeSetup | kHavenNativeClip)) == (kHavenNativeSetup | kHavenNativeClip))
        {
            havenSeqSettle(vu, st);
            return pc == 0x1810u ? havenNativeRunShadowVol<true>(vu, vuData, dataSize, gs, memory)
                                 : havenNativeRunShadowVol<false>(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeE6) && pc == 0x1800u &&
            (s.vi[12] == 0 || (nativeFlags & kHavenNativeSetup)))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunE6<false>(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeC8) && pc == 0x1800u &&
            (s.vi[12] == 0 || (nativeFlags & (kHavenNativeSetup | kHavenNativeClip)) == (kHavenNativeSetup | kHavenNativeClip)))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunC6(vu, vuData, dataSize, gs, memory, true);
        }
        if ((nativeFlags & kHavenNativeC6) && pc == 0x1800u &&
            (s.vi[12] == 0 || (nativeFlags & (kHavenNativeSetup | kHavenNativeClip)) == (kHavenNativeSetup | kHavenNativeClip)))
        {
            havenSeqSettle(vu, st);
            return havenNativeRunC6(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativePlanet) && pc == 0x1800u)
        {
            havenSeqSettle(vu, st);
            return havenNativeRunPlanet(vu, vuData, dataSize, gs, memory);
        }
        if ((nativeFlags & kHavenNativeMain) && pc == 0x1800u)
        {
            // Clipping path (vi12 != 0) requires shared clipper hash too
            if (s.vi[12] != 0 && !(nativeFlags & kHavenNativeClip))
                return false;
            havenSeqSettle(vu, st);
            return havenNativeRunMainWorld(vu, vuData, dataSize, gs, memory);
        }
        return false;
    }
}
