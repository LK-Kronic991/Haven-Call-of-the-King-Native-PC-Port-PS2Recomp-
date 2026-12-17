// haven-local: EE MMI (128-bit multimedia) instructions, written lane by lane from the EE Core
// Instruction Set Manual (and PCSX2's interpreter where the manual leaves a detail open).
//
// PS2Recomp's own translations of many of these were wrong: PMULTH/PMADDH/PMSUBH summed all products
// into one 64-bit value instead of 8 separate halfword products, PEXEW/PEXEH/PEXCH/PROT3W/PREVH moved
// the wrong lanes, PINTH/PINTEH interleaved the wrong halves, PABSW/PABSH read the wrong register and
// didn't saturate, PADDUH/PSUBUH didn't saturate, PMULTW/PMADDW/PDIVW and friends only did one lane,
// PMFHI/PMFLO/PMTHI/PMTLO moved 64 or 32 bits instead of 128. Haven's weather/light colour code
// (Wfx3ReadBilinearPixel2Asm -> Wfx3Eval) uses PMULTH/PMADDH/PEXEW, so every light came out green.
//
// The recompiler now emits havenMmiExec(ctx, <instruction word>) for every MMI instruction except the
// plain non-parallel ones (MADD/MULT1/DIV1/MFHI1/...), which it translates correctly itself.
#pragma once
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

namespace HavenMmi
{
    union V
    {
        uint8_t ub[16];
        int8_t sb[16];
        uint16_t uh[8];
        int16_t sh[8];
        uint32_t uw[4];
        int32_t sw[4];
        uint64_t ud[2];
        int64_t sd[2];
    };

    template <typename Ctx>
    inline V get(const Ctx *ctx, uint32_t r)
    {
        V v;
        if (r == 0)
            std::memset(&v, 0, sizeof(v));
        else
            std::memcpy(&v, &ctx->r[r], 16);
        return v;
    }
    template <typename Ctx>
    inline void put(Ctx *ctx, uint32_t r, const V &v)
    {
        if (r != 0)
            std::memcpy(&ctx->r[r], &v, 16);
    }
    template <typename Ctx>
    inline V lo128(const Ctx *ctx)
    {
        V v;
        v.ud[0] = ctx->lo;
        v.ud[1] = ctx->lo1;
        return v;
    }
    template <typename Ctx>
    inline V hi128(const Ctx *ctx)
    {
        V v;
        v.ud[0] = ctx->hi;
        v.ud[1] = ctx->hi1;
        return v;
    }
    template <typename Ctx>
    inline void setLo(Ctx *ctx, const V &v)
    {
        ctx->lo = v.ud[0];
        ctx->lo1 = v.ud[1];
    }
    template <typename Ctx>
    inline void setHi(Ctx *ctx, const V &v)
    {
        ctx->hi = v.ud[0];
        ctx->hi1 = v.ud[1];
    }

    inline int32_t sat32(int64_t v) { return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : static_cast<int32_t>(v); }
    inline int16_t sat16(int32_t v) { return v > INT16_MAX ? INT16_MAX : v < INT16_MIN ? INT16_MIN : static_cast<int16_t>(v); }
    inline int8_t sat8(int32_t v) { return v > INT8_MAX ? INT8_MAX : v < INT8_MIN ? INT8_MIN : static_cast<int8_t>(v); }
    inline uint64_t sext(uint32_t v) { return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v))); }
    inline uint32_t plzcw(uint32_t x)
    {
        if (x & 0x80000000u)
            x = ~x;
        uint32_t n = 0;
        for (uint32_t bit = 0x80000000u; bit && !(x & bit); bit >>= 1)
            ++n;
        return n - 1u; // leading bits equal to the sign bit, not counting the sign bit itself
    }

    // Parallel halfword multiply family: products of halfword i go to LO/HI word slots as the EE does.
    // slot(i): 0->LO.w0 1->LO.w1 2->HI.w0 3->HI.w1 4->LO.w2 5->LO.w3 6->HI.w2 7->HI.w3
    template <typename Ctx, typename F>
    inline void halfMul(Ctx *ctx, uint32_t rd, const V &s, const V &t, F &&combine)
    {
        V lo = lo128(ctx), hi = hi128(ctx);
        static const int kSlot[8] = {0, 1, 0, 1, 2, 3, 2, 3};
        for (int i = 0; i < 8; ++i)
        {
            const int32_t p = static_cast<int32_t>(s.sh[i]) * static_cast<int32_t>(t.sh[i]);
            V &dst = ((i >> 1) & 1) ? hi : lo;
            dst.uw[kSlot[i]] = combine(dst.uw[kSlot[i]], p);
        }
        setLo(ctx, lo);
        setHi(ctx, hi);
        V d;
        d.uw[0] = lo.uw[0];
        d.uw[1] = hi.uw[0];
        d.uw[2] = lo.uw[2];
        d.uw[3] = hi.uw[2];
        put(ctx, rd, d);
    }

    template <typename Ctx>
    inline void exec(Ctx *ctx, uint32_t raw)
    {
        const uint32_t rs = (raw >> 21) & 31u, rt = (raw >> 16) & 31u, rd = (raw >> 11) & 31u, sa = (raw >> 6) & 31u;
        const uint32_t funct = raw & 63u;
        const V s = get(ctx, rs), t = get(ctx, rt);
        V d = get(ctx, rd);
        switch (funct)
        {
        case 0x04: // PLZCW (low doubleword only)
            d.uw[0] = plzcw(s.uw[0]);
            d.uw[1] = plzcw(s.uw[1]);
            put(ctx, rd, d);
            return;
        case 0x34: for (int i = 0; i < 8; ++i) d.uh[i] = static_cast<uint16_t>(t.uh[i] << (sa & 15u)); put(ctx, rd, d); return; // PSLLH
        case 0x36: for (int i = 0; i < 8; ++i) d.uh[i] = static_cast<uint16_t>(t.uh[i] >> (sa & 15u)); put(ctx, rd, d); return; // PSRLH
        case 0x37: for (int i = 0; i < 8; ++i) d.sh[i] = static_cast<int16_t>(t.sh[i] >> (sa & 15u)); put(ctx, rd, d); return;  // PSRAH
        case 0x3C: for (int i = 0; i < 4; ++i) d.uw[i] = t.uw[i] << sa; put(ctx, rd, d); return;                                // PSLLW
        case 0x3E: for (int i = 0; i < 4; ++i) d.uw[i] = t.uw[i] >> sa; put(ctx, rd, d); return;                                // PSRLW
        case 0x3F: for (int i = 0; i < 4; ++i) d.sw[i] = t.sw[i] >> sa; put(ctx, rd, d); return;                                // PSRAW
        case 0x30: // PMFHL
        {
            const V lo = lo128(ctx), hi = hi128(ctx);
            switch (sa)
            {
            case 0: d.uw[0] = lo.uw[0]; d.uw[1] = hi.uw[0]; d.uw[2] = lo.uw[2]; d.uw[3] = hi.uw[2]; break; // LW
            case 1: d.uw[0] = lo.uw[1]; d.uw[1] = hi.uw[1]; d.uw[2] = lo.uw[3]; d.uw[3] = hi.uw[3]; break; // UW
            case 2: // SLW
                for (int j = 0; j < 2; ++j)
                {
                    const int64_t v = static_cast<int64_t>((static_cast<uint64_t>(hi.uw[2 * j]) << 32) | lo.uw[2 * j]);
                    d.sd[j] = sat32(v);
                }
                break;
            case 3: // LH
                d.uh[0] = lo.uh[0]; d.uh[1] = lo.uh[2]; d.uh[2] = hi.uh[0]; d.uh[3] = hi.uh[2];
                d.uh[4] = lo.uh[4]; d.uh[5] = lo.uh[6]; d.uh[6] = hi.uh[4]; d.uh[7] = hi.uh[6];
                break;
            case 4: // SH
                d.sh[0] = sat16(lo.sw[0]); d.sh[1] = sat16(lo.sw[1]); d.sh[2] = sat16(hi.sw[0]); d.sh[3] = sat16(hi.sw[1]);
                d.sh[4] = sat16(lo.sw[2]); d.sh[5] = sat16(lo.sw[3]); d.sh[6] = sat16(hi.sw[2]); d.sh[7] = sat16(hi.sw[3]);
                break;
            default: return;
            }
            put(ctx, rd, d);
            return;
        }
        case 0x31: // PMTHL.LW
        {
            if (sa != 0)
                return;
            V lo = lo128(ctx), hi = hi128(ctx);
            lo.uw[0] = s.uw[0]; hi.uw[0] = s.uw[1]; lo.uw[2] = s.uw[2]; hi.uw[2] = s.uw[3];
            setLo(ctx, lo);
            setHi(ctx, hi);
            return;
        }
        case 0x08: // MMI0
            switch (sa)
            {
            case 0: for (int i = 0; i < 4; ++i) d.uw[i] = s.uw[i] + t.uw[i]; break; // PADDW
            case 1: for (int i = 0; i < 4; ++i) d.uw[i] = s.uw[i] - t.uw[i]; break; // PSUBW
            case 2: for (int i = 0; i < 4; ++i) d.uw[i] = s.sw[i] > t.sw[i] ? ~0u : 0u; break; // PCGTW
            case 3: for (int i = 0; i < 4; ++i) d.sw[i] = s.sw[i] > t.sw[i] ? s.sw[i] : t.sw[i]; break; // PMAXW
            case 4: for (int i = 0; i < 8; ++i) d.uh[i] = static_cast<uint16_t>(s.uh[i] + t.uh[i]); break; // PADDH
            case 5: for (int i = 0; i < 8; ++i) d.uh[i] = static_cast<uint16_t>(s.uh[i] - t.uh[i]); break; // PSUBH
            case 6: for (int i = 0; i < 8; ++i) d.uh[i] = s.sh[i] > t.sh[i] ? 0xFFFFu : 0u; break; // PCGTH
            case 7: for (int i = 0; i < 8; ++i) d.sh[i] = s.sh[i] > t.sh[i] ? s.sh[i] : t.sh[i]; break; // PMAXH
            case 8: for (int i = 0; i < 16; ++i) d.ub[i] = static_cast<uint8_t>(s.ub[i] + t.ub[i]); break; // PADDB
            case 9: for (int i = 0; i < 16; ++i) d.ub[i] = static_cast<uint8_t>(s.ub[i] - t.ub[i]); break; // PSUBB
            case 10: for (int i = 0; i < 16; ++i) d.ub[i] = s.sb[i] > t.sb[i] ? 0xFFu : 0u; break; // PCGTB
            case 16: for (int i = 0; i < 4; ++i) d.sw[i] = sat32(static_cast<int64_t>(s.sw[i]) + t.sw[i]); break; // PADDSW
            case 17: for (int i = 0; i < 4; ++i) d.sw[i] = sat32(static_cast<int64_t>(s.sw[i]) - t.sw[i]); break; // PSUBSW
            case 18: d.uw[0] = t.uw[0]; d.uw[1] = s.uw[0]; d.uw[2] = t.uw[1]; d.uw[3] = s.uw[1]; break; // PEXTLW
            case 19: d.uw[0] = t.uw[0]; d.uw[1] = t.uw[2]; d.uw[2] = s.uw[0]; d.uw[3] = s.uw[2]; break; // PPACW
            case 20: for (int i = 0; i < 8; ++i) d.sh[i] = sat16(static_cast<int32_t>(s.sh[i]) + t.sh[i]); break; // PADDSH
            case 21: for (int i = 0; i < 8; ++i) d.sh[i] = sat16(static_cast<int32_t>(s.sh[i]) - t.sh[i]); break; // PSUBSH
            case 22: for (int i = 0; i < 4; ++i) { d.uh[2 * i] = t.uh[i]; d.uh[2 * i + 1] = s.uh[i]; } break; // PEXTLH
            case 23: for (int i = 0; i < 4; ++i) { d.uh[i] = t.uh[2 * i]; d.uh[i + 4] = s.uh[2 * i]; } break; // PPACH
            case 24: for (int i = 0; i < 16; ++i) d.sb[i] = sat8(static_cast<int32_t>(s.sb[i]) + t.sb[i]); break; // PADDSB
            case 25: for (int i = 0; i < 16; ++i) d.sb[i] = sat8(static_cast<int32_t>(s.sb[i]) - t.sb[i]); break; // PSUBSB
            case 26: for (int i = 0; i < 8; ++i) { d.ub[2 * i] = t.ub[i]; d.ub[2 * i + 1] = s.ub[i]; } break; // PEXTLB
            case 27: for (int i = 0; i < 8; ++i) { d.ub[i] = t.ub[2 * i]; d.ub[i + 8] = s.ub[2 * i]; } break; // PPACB
            case 30: // PEXT5
                for (int i = 0; i < 4; ++i)
                {
                    const uint32_t c = t.uw[i];
                    d.uw[i] = ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c >> 15) & 1u) << 31);
                }
                break;
            case 31: // PPAC5
                for (int i = 0; i < 4; ++i)
                {
                    const uint32_t c = t.uw[i];
                    d.uw[i] = ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | (((c >> 31) & 1u) << 15);
                }
                break;
            default: return;
            }
            put(ctx, rd, d);
            return;
        case 0x28: // MMI1
            switch (sa)
            {
            case 1: for (int i = 0; i < 4; ++i) d.sw[i] = t.sw[i] == INT32_MIN ? INT32_MAX : (t.sw[i] < 0 ? -t.sw[i] : t.sw[i]); break; // PABSW
            case 2: for (int i = 0; i < 4; ++i) d.uw[i] = s.uw[i] == t.uw[i] ? ~0u : 0u; break; // PCEQW
            case 3: for (int i = 0; i < 4; ++i) d.sw[i] = s.sw[i] < t.sw[i] ? s.sw[i] : t.sw[i]; break; // PMINW
            case 4: // PADSBH
                for (int i = 0; i < 4; ++i) d.uh[i] = static_cast<uint16_t>(s.uh[i] - t.uh[i]);
                for (int i = 4; i < 8; ++i) d.uh[i] = static_cast<uint16_t>(s.uh[i] + t.uh[i]);
                break;
            case 5: for (int i = 0; i < 8; ++i) d.sh[i] = t.sh[i] == INT16_MIN ? INT16_MAX : static_cast<int16_t>(t.sh[i] < 0 ? -t.sh[i] : t.sh[i]); break; // PABSH
            case 6: for (int i = 0; i < 8; ++i) d.uh[i] = s.uh[i] == t.uh[i] ? 0xFFFFu : 0u; break; // PCEQH
            case 7: for (int i = 0; i < 8; ++i) d.sh[i] = s.sh[i] < t.sh[i] ? s.sh[i] : t.sh[i]; break; // PMINH
            case 10: for (int i = 0; i < 16; ++i) d.ub[i] = s.ub[i] == t.ub[i] ? 0xFFu : 0u; break; // PCEQB
            case 16: for (int i = 0; i < 4; ++i) { const uint64_t v = static_cast<uint64_t>(s.uw[i]) + t.uw[i]; d.uw[i] = v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(v); } break; // PADDUW
            case 17: for (int i = 0; i < 4; ++i) d.uw[i] = s.uw[i] > t.uw[i] ? s.uw[i] - t.uw[i] : 0u; break; // PSUBUW
            case 18: d.uw[0] = t.uw[2]; d.uw[1] = s.uw[2]; d.uw[2] = t.uw[3]; d.uw[3] = s.uw[3]; break; // PEXTUW
            case 20: for (int i = 0; i < 8; ++i) { const uint32_t v = static_cast<uint32_t>(s.uh[i]) + t.uh[i]; d.uh[i] = v > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(v); } break; // PADDUH
            case 21: for (int i = 0; i < 8; ++i) d.uh[i] = s.uh[i] > t.uh[i] ? static_cast<uint16_t>(s.uh[i] - t.uh[i]) : 0u; break; // PSUBUH
            case 22: for (int i = 0; i < 4; ++i) { d.uh[2 * i] = t.uh[i + 4]; d.uh[2 * i + 1] = s.uh[i + 4]; } break; // PEXTUH
            case 24: for (int i = 0; i < 16; ++i) { const uint32_t v = static_cast<uint32_t>(s.ub[i]) + t.ub[i]; d.ub[i] = v > 0xFFu ? 0xFFu : static_cast<uint8_t>(v); } break; // PADDUB
            case 25: for (int i = 0; i < 16; ++i) d.ub[i] = s.ub[i] > t.ub[i] ? static_cast<uint8_t>(s.ub[i] - t.ub[i]) : 0u; break; // PSUBUB
            case 26: for (int i = 0; i < 8; ++i) { d.ub[2 * i] = t.ub[i + 8]; d.ub[2 * i + 1] = s.ub[i + 8]; } break; // PEXTUB
            case 27: // QFSRV: low 128 bits of (rs:rt) >> SA bits (MTSAB/MTSAH store byte/halfword counts as bits)
            {
                const uint32_t shift = ctx->sa & 0x7Fu;
                uint64_t w[5] = {t.ud[0], t.ud[1], s.ud[0], s.ud[1], 0};
                const uint32_t q = shift >> 6, b = shift & 63u;
                for (int i = 0; i < 2; ++i)
                {
                    const uint64_t lo = w[i + q], hi = w[i + q + 1];
                    d.ud[i] = b ? (lo >> b) | (hi << (64u - b)) : lo;
                }
                break;
            }
            default: return;
            }
            put(ctx, rd, d);
            return;
        case 0x09: // MMI2
            switch (sa)
            {
            case 0: case 4: // PMADDW / PMSUBW
            {
                V lo = lo128(ctx), hi = hi128(ctx);
                for (int j = 0; j < 2; ++j)
                {
                    const int64_t acc = static_cast<int64_t>((static_cast<uint64_t>(hi.uw[2 * j]) << 32) | lo.uw[2 * j]);
                    const int64_t p = static_cast<int64_t>(s.sw[2 * j]) * t.sw[2 * j];
                    const int64_t r = sa == 0 ? acc + p : acc - p;
                    lo.ud[j] = sext(static_cast<uint32_t>(r));
                    hi.ud[j] = sext(static_cast<uint32_t>(static_cast<uint64_t>(r) >> 32));
                    d.sd[j] = r;
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                break;
            }
            case 2: for (int j = 0; j < 2; ++j) d.ud[j] = sext(t.uw[2 * j] << (s.uw[2 * j] & 31u)); break; // PSLLVW
            case 3: for (int j = 0; j < 2; ++j) d.ud[j] = sext(t.uw[2 * j] >> (s.uw[2 * j] & 31u)); break; // PSRLVW
            case 8: d = hi128(ctx); break; // PMFHI
            case 9: d = lo128(ctx); break; // PMFLO
            case 10: for (int i = 0; i < 4; ++i) { d.uh[2 * i] = t.uh[i]; d.uh[2 * i + 1] = s.uh[i + 4]; } break; // PINTH
            case 12: // PMULTW
            {
                V lo, hi;
                for (int j = 0; j < 2; ++j)
                {
                    const int64_t p = static_cast<int64_t>(s.sw[2 * j]) * t.sw[2 * j];
                    lo.ud[j] = sext(static_cast<uint32_t>(p));
                    hi.ud[j] = sext(static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32));
                    d.sd[j] = p;
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                break;
            }
            case 13: // PDIVW
            {
                V lo = lo128(ctx), hi = hi128(ctx);
                for (int j = 0; j < 2; ++j)
                {
                    const int32_t a = s.sw[2 * j], b = t.sw[2 * j];
                    int32_t q, r;
                    if (a == INT32_MIN && b == -1) { q = INT32_MIN; r = 0; }
                    else if (b != 0) { q = a / b; r = a % b; }
                    else { q = a < 0 ? 1 : -1; r = a; }
                    lo.sd[j] = q;
                    hi.sd[j] = r;
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                return; // rd not written
            }
            case 14: d.ud[0] = t.ud[0]; d.ud[1] = s.ud[0]; break; // PCPYLD
            case 16: halfMul(ctx, rd, s, t, [](uint32_t a, int32_t p) { return a + static_cast<uint32_t>(p); }); return; // PMADDH
            case 17: case 21: // PHMADH / PHMSBH
            {
                V lo, hi;
                for (int j = 0; j < 4; ++j)
                {
                    const int32_t pOdd = static_cast<int32_t>(s.sh[2 * j + 1]) * t.sh[2 * j + 1];
                    const int32_t pEven = static_cast<int32_t>(s.sh[2 * j]) * t.sh[2 * j];
                    const uint32_t sum = sa == 17 ? static_cast<uint32_t>(pOdd) + static_cast<uint32_t>(pEven)
                                                  : static_cast<uint32_t>(pOdd) - static_cast<uint32_t>(pEven);
                    V &dst = (j & 1) ? hi : lo;
                    const int w = (j >> 1) * 2;
                    dst.uw[w] = sum;
                    dst.uw[w + 1] = sa == 17 ? static_cast<uint32_t>(pOdd) : ~static_cast<uint32_t>(pOdd);
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                d.uw[0] = lo.uw[0]; d.uw[1] = hi.uw[0]; d.uw[2] = lo.uw[2]; d.uw[3] = hi.uw[2];
                break;
            }
            case 18: for (int j = 0; j < 2; ++j) d.ud[j] = s.ud[j] & t.ud[j]; break; // PAND
            case 19: for (int j = 0; j < 2; ++j) d.ud[j] = s.ud[j] ^ t.ud[j]; break; // PXOR
            case 20: halfMul(ctx, rd, s, t, [](uint32_t a, int32_t p) { return a - static_cast<uint32_t>(p); }); return; // PMSUBH
            case 26: d = t; d.uh[0] = t.uh[2]; d.uh[2] = t.uh[0]; d.uh[4] = t.uh[6]; d.uh[6] = t.uh[4]; break; // PEXEH
            case 27: for (int j = 0; j < 2; ++j) for (int i = 0; i < 4; ++i) d.uh[4 * j + i] = t.uh[4 * j + 3 - i]; break; // PREVH
            case 28: halfMul(ctx, rd, s, t, [](uint32_t, int32_t p) { return static_cast<uint32_t>(p); }); return; // PMULTH
            case 29: // PDIVBW
            {
                V lo, hi;
                const int16_t b = t.sh[0];
                for (int i = 0; i < 4; ++i)
                {
                    const int32_t a = s.sw[i];
                    if (a == INT32_MIN && b == -1) { lo.sw[i] = INT32_MIN; hi.sw[i] = 0; }
                    else if (b != 0) { lo.sw[i] = a / b; hi.sw[i] = static_cast<int16_t>(a % b); }
                    else { lo.sw[i] = a < 0 ? 1 : -1; hi.sw[i] = a; }
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                return; // rd not written
            }
            case 30: d = t; d.uw[0] = t.uw[2]; d.uw[2] = t.uw[0]; break; // PEXEW
            case 31: d.uw[0] = t.uw[1]; d.uw[1] = t.uw[2]; d.uw[2] = t.uw[0]; d.uw[3] = t.uw[3]; break; // PROT3W
            default: return;
            }
            put(ctx, rd, d);
            return;
        case 0x29: // MMI3
            switch (sa)
            {
            case 0: // PMADDUW
            {
                V lo = lo128(ctx), hi = hi128(ctx);
                for (int j = 0; j < 2; ++j)
                {
                    const uint64_t acc = (static_cast<uint64_t>(hi.uw[2 * j]) << 32) | lo.uw[2 * j];
                    const uint64_t r = acc + static_cast<uint64_t>(s.uw[2 * j]) * t.uw[2 * j];
                    lo.ud[j] = sext(static_cast<uint32_t>(r));
                    hi.ud[j] = sext(static_cast<uint32_t>(r >> 32));
                    d.ud[j] = r;
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                break;
            }
            case 3: for (int j = 0; j < 2; ++j) d.sd[j] = t.sw[2 * j] >> (s.uw[2 * j] & 31u); break; // PSRAVW
            case 8: setHi(ctx, s); return; // PMTHI
            case 9: setLo(ctx, s); return; // PMTLO
            case 10: for (int i = 0; i < 4; ++i) { d.uh[2 * i] = t.uh[2 * i]; d.uh[2 * i + 1] = s.uh[2 * i]; } break; // PINTEH
            case 12: // PMULTUW
            {
                V lo, hi;
                for (int j = 0; j < 2; ++j)
                {
                    const uint64_t p = static_cast<uint64_t>(s.uw[2 * j]) * t.uw[2 * j];
                    lo.ud[j] = sext(static_cast<uint32_t>(p));
                    hi.ud[j] = sext(static_cast<uint32_t>(p >> 32));
                    d.ud[j] = p;
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                break;
            }
            case 13: // PDIVUW
            {
                V lo = lo128(ctx), hi = hi128(ctx);
                for (int j = 0; j < 2; ++j)
                {
                    const uint32_t a = s.uw[2 * j], b = t.uw[2 * j];
                    if (b != 0) { lo.ud[j] = sext(a / b); hi.ud[j] = sext(a % b); }
                    else { lo.ud[j] = ~0ull; hi.ud[j] = sext(a); }
                }
                setLo(ctx, lo);
                setHi(ctx, hi);
                return; // rd not written
            }
            case 14: d.ud[0] = s.ud[1]; d.ud[1] = t.ud[1]; break; // PCPYUD
            case 18: for (int j = 0; j < 2; ++j) d.ud[j] = s.ud[j] | t.ud[j]; break; // POR
            case 19: for (int j = 0; j < 2; ++j) d.ud[j] = ~(s.ud[j] | t.ud[j]); break; // PNOR
            case 26: d = t; d.uh[1] = t.uh[2]; d.uh[2] = t.uh[1]; d.uh[5] = t.uh[6]; d.uh[6] = t.uh[5]; break; // PEXCH
            case 27: for (int i = 0; i < 4; ++i) { d.uh[i] = t.uh[0]; d.uh[i + 4] = t.uh[4]; } break; // PCPYH
            case 30: d = t; d.uw[1] = t.uw[2]; d.uw[2] = t.uw[1]; break; // PEXCW
            default: return;
            }
            put(ctx, rd, d);
            return;
        default:
            return;
        }
    }
}
