// haven-local: native C++ version of Haven's terrain VU1 renderer 000002ff082972f9 (image 30585b5c...).
// Included by haven_vu1_native.inl (inside its anonymous namespace).
//
// The program is a recursive quadtree: 0x00f0 sets up matrices / light colours, then calls the patch
// routine 0x0438 for the root patch. A patch is culled (FSAND sign test), drawn as a leaf (0x0a98: one
// 66-qword strip packet built at vi4 = 512 / 578 and XGKICKed at 0x1868, neighbour-LOD fix-ups through
// the jump table at 0x0030) or split into 4 children (0x18a8, recursion through BAL / JR with vi15 saved
// on the vi1 stack). The final XGKICK of q760 is at 0x0340.
//
// The straight-line blocks come from tools/vucap/terrain_gen.py (haven_vu1_terrain_gen.inl): every
// pair is translated with the reference interpreter's value semantics. Timing-dependent reads were
// pinned with a tracing build of the reference interpreter: every MULq / ADDq reads the Q of one fixed
// DIV, FSAND 0x0530 sees the sign-sticky flags of 0x0508 (incl. its products) and 0x0510 only (FSSET
// 0x0500 clears the rest), FMAND 0x05b0 reads the MAC flags of 0x0590.
//
// Supported: the paths seen in game (q5.w != 0, leaves at depth 0..2, with or without the 0x2138 fade). Anything else (the
// 0x0720 / 0x0e10 / 0x1078 paths, depth 3, an unexpected jump) restores VU memory and lets
// the emulator run the program. GIF packets are buffered and only submitted when the run succeeds.

struct HavenTerrRun
{
    __m128 vf[32];
    __m128 acc;
    float I = 0.0f;
    int32_t vi[16];
    uint8_t *mem = nullptr;
    uint32_t ds = 0;
    uint32_t jr = 0;
    bool br = false;
    bool bail = false;
    uint32_t ss = 0;      // status flag bits (Z/S/U/O) OR-ed since FSSET 0x0500, incl. product sticky
    uint32_t fl0508 = 0, fl0510 = 0, fl0590 = 0, mac0590 = 0;
    float q11d0 = 0, q1208 = 0, q1240 = 0, q1288 = 0, q12c0 = 0, q12f8 = 0, q1378 = 0, q1408 = 0, q1488 = 0;
    float qLast = 0;
    float p0e90 = 0, p0ee8 = 0, pLast = 0;
    std::vector<uint8_t> *gif = nullptr;       // XGKICK packets, back to back
    std::vector<uint32_t> *gifSizes = nullptr; // bytes per XGKICK
};

inline __m128 tN(__m128 v) { return havenSseNorm(v); }
inline __m128 tSel(__m128 o, __m128 n, uint32_t d) { return d == 15u ? n : HavenLitOps::sel(o, n, d); }
inline __m128 tSplat(__m128 v, int l) { return HavenLitOps::splat(v, l); }
inline float tLane(__m128 v, int l) { return HavenLitOps::lane(v, l); }
inline uint32_t tBitsOf(__m128 v, int l) { return HavenLitOps::bits(v, l); }
inline float tBits(uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
inline float tNs(float f) { return havenNorm(f); }
// MAX / MINI: raw bits, no denormal flush (havenMinMax4): the fade path 0x2138 sends integer alpha through MAXbc.
template <bool Max>
inline __m128 tMinMax(__m128 a, __m128 b)
{
    alignas(16) float fa[4], fb[4], r[4];
    _mm_store_ps(fa, a);
    _mm_store_ps(fb, b);
    havenMinMax4<Max>(fa, fb, r);
    return _mm_load_ps(r);
}

// FMAC value path (havenFmac<0>): normalized operands, float op (round toward zero), normalized result
template <uint8_t K>
inline __m128 tFmac(__m128 a, __m128 b, __m128 c)
{
    a = tN(a);
    b = tN(b);
    if constexpr (K == kHavenOpAdd) return tN(_mm_add_ps(a, b));
    else if constexpr (K == kHavenOpSub) return tN(_mm_sub_ps(a, b));
    else if constexpr (K == kHavenOpMul) return tN(_mm_mul_ps(a, b));
    else if constexpr (K == kHavenOpMadd) return tN(_mm_add_ps(tN(c), _mm_mul_ps(a, b)));
    else return tN(_mm_sub_ps(tN(c), _mm_mul_ps(a, b)));
}
// Same op with the exact MAC / status / product-sticky flags of the reference engine.
// fl = mac | (status | sticky) << 16
template <uint8_t K>
inline __m128 tFmacF(uint8_t dest, __m128 a, __m128 b, __m128 c, uint32_t &fl)
{
    alignas(16) float fa[4], fb[4], fc[4], r[4];
    _mm_store_ps(fa, tN(a));
    _mm_store_ps(fb, tN(b));
    _mm_store_ps(fc, tN(c));
    uint32_t mac = 0, status = 0, sticky = 0;
    havenFmacLanes<K>(dest, fa, fb, fc, K == kHavenOpMadd || K == kHavenOpMsub, false, r, mac, status, sticky);
    fl = mac | ((status | sticky) & 0xFu) << 16;
    // lanes outside dest were not classified; they are dropped by tSel
    return _mm_load_ps(r);
}
inline void tSsAccum(HavenTerrRun &R, uint32_t fl) { R.ss |= (fl >> 16) & 0xFu; }
inline int32_t tFsand0530(const HavenTerrRun &R) { return (R.ss & 0x2u) ? 0x80 : 0; } // FSAND vi5, 0x080 (sign sticky)

inline __m128 tFtoi(__m128 v, float scale)
{
    if (scale == 1.0f)
        return _mm_castsi128_ps(havenSseFtoi0(tN(v)));
    return HavenLitOps::ftoi(v, scale);
}
inline __m128 tItof(__m128 raw, float scale)
{
    if (scale == 1.0f)
        return _mm_cvtepi32_ps(_mm_castps_si128(raw));
    return HavenLitOps::itof(raw, scale);
}
// ESUM P, vf[vs] (reference lower op)
inline float tEsum(__m128 v)
{
    alignas(16) float f[4];
    _mm_store_ps(f, tN(v));
    float sum = 0.0f;
    for (int i = 0; i < 4; ++i)
        sum += f[i];
    return havenNorm(sum);
}

// DIV Q, num, den (reference lower op)
inline float tDiv(float num, float den)
{
    num = havenNorm(num);
    den = havenNorm(den);
    float r;
    if (den == 0.0f)
        r = std::signbit(num) != std::signbit(den) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
    else
        r = num / den;
    return havenNorm(r);
}

// VU data addressing exactly like the reference LQ / SQ / ILW / ILWR / ISWR
inline uint32_t tQ(const HavenTerrRun &R, int32_t q) { return (static_cast<uint32_t>(q) * 16u) & (R.ds - 1u); }
inline uint32_t tQr(const HavenTerrRun &R, int32_t vi) { return (static_cast<uint32_t>(static_cast<uint16_t>(vi)) * 16u) & (R.ds - 1u); }
inline __m128 tLd(const HavenTerrRun &R, uint32_t addr) { return _mm_loadu_ps(reinterpret_cast<const float *>(R.mem + addr)); }
inline void tSt(HavenTerrRun &R, uint32_t addr, __m128 v, uint32_t dest)
{
    if (dest == 15u)
    {
        _mm_storeu_ps(reinterpret_cast<float *>(R.mem + addr), v);
        return;
    }
    alignas(16) uint32_t w[4];
    _mm_store_ps(reinterpret_cast<float *>(w), v);
    for (int c = 0; c < 4; ++c)
        if (dest & (8u >> c))
            std::memcpy(R.mem + addr + 4 * c, &w[c], 4);
}
inline int32_t tLdw(const HavenTerrRun &R, uint32_t addr, int comp)
{
    uint32_t v;
    std::memcpy(&v, R.mem + addr + comp * 4, 4);
    return static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
}
inline void tStw(HavenTerrRun &R, uint32_t addr, int32_t vi, uint32_t dest)
{
    const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(vi & 0xFFFF));
    for (int c = 0; c < 4; ++c)
        if (dest & (8u >> c))
            std::memcpy(R.mem + addr + 4 * c, &val, 4);
}
// XGKICK: copy the packet (GIF tags up to EOP) as it is in VU memory now; submitted at the end of the run.
inline void tXgkick(HavenTerrRun &R, int32_t qaddr)
{
    const uint32_t src = (static_cast<uint32_t>(qaddr) * 16u) % R.ds;
    std::vector<uint8_t> &g = *R.gif;
    const size_t base = g.size();
    uint32_t off = 0;
    for (;;)
    {
        if (off > 0x10000u - 16u) { R.bail = true; return; }
        uint8_t tag[16];
        for (uint32_t i = 0; i < 16u; ++i)
            tag[i] = R.mem[(src + off + i) % R.ds];
        uint64_t tagLo;
        std::memcpy(&tagLo, tag, 8);
        const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
        const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
        if (nreg == 0u)
            nreg = 16u;
        uint64_t bytes = 16u;
        if (format == 0u)
            bytes += static_cast<uint64_t>(nloop) * nreg * 16u;
        else if (format == 1u)
            bytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
        else
            bytes += static_cast<uint64_t>(nloop) * 16u;
        if (off + bytes > 0x10000u) { R.bail = true; return; }
        g.resize(base + off + bytes);
        for (uint64_t i = 0; i < bytes; ++i)
            g[base + off + i] = R.mem[(src + off + i) % R.ds];
        off += static_cast<uint32_t>(bytes);
        if ((tagLo >> 15) & 1u)
            break;
    }
    R.gifSizes->push_back(off);
}

#include "haven_vu1_terrain_gen.inl"

inline void havenTerrRet(HavenTerrRun &R, uint32_t ret)
{
    if (R.jr != ret)
        R.bail = true;
}

void havenTerrPatch(HavenTerrRun &R, uint32_t ret);

// 0x0a98: leaf (entered after the delay slot 0x05c8)
inline void havenTerrLeaf(HavenTerrRun &R, uint32_t ret)
{
    havenTerr_0a98(R);
    if (R.br)
        havenTerr_2138(R);                      // q6.w != 0 -> ends with B 0x0ab8
    havenTerr_0ab8(R);                          // B 0x0d08
    havenTerr_0d08(R);
    if (R.br)
        havenTerr_0e10(R);                      // q5.w == 0 -> 0x0e10..0x1000
    else
    {
        havenTerr_0dc8(R);
        if (R.br)
            havenTerr_0c48(R);                  // vi14 == 0
        else
        {
            havenTerr_0de0(R);
            if (R.br)
                havenTerr_0b88(R);              // vi14 == 1
            else
            {
                havenTerr_0df0(R);
                if (R.br)
                    havenTerr_0ac8(R);          // vi14 == 2
                else
                    havenTerr_0e10(R);          // vi14 >= 3 -> 0x0e10..0x1000
            }
        }
    }
    havenTerr_1008(R);
    if (R.br)
        havenTerr_1078(R);                      // q5.w == 0 -> 0x1078..0x10f8
    else
    {
        havenTerr_1058(R);
        if (!R.br)
            havenTerr_1078(R);                  // vi14 >= 3 -> 0x1078..0x10f8
    }
    havenTerr_1108(R);                          // ends with JR vi3 into the jump table
    const uint32_t t = R.jr;
    if (t < 0x30u || t > 0xb0u || (t & 15u) != 0u) { R.bail = true; return; }
    switch (kHavenTerrJumpTable[(t - 0x30u) >> 4])
    {
    case 0x1868: break;
    case 0x1758: havenTerr_1758(R); break;
    case 0x17e0: havenTerr_17e0(R); break;
    case 0x1600: havenTerr_1600(R); break;
    case 0x16d0: havenTerr_16d0(R); break;
    case 0x15b8: havenTerr_15b8(R); break;
    case 0x1648: havenTerr_1648(R); break;
    case 0x1528: havenTerr_1528(R); break;
    case 0x1570: havenTerr_1570(R); break;
    default: R.bail = true; return;
    }
    havenTerr_1868(R);                          // XGKICK vi4, swap the 512 / 578 buffers
    if (!R.br)
        havenTerr_1890(R);
    havenTerr_1898(R);                          // JR vi15
    havenTerrRet(R, ret);
}

// 0x0728: deep split into 4 children (q5.w == 0 or vi14 >= 3; 0x0720 already executed)
inline void havenTerrSplitDeep(HavenTerrRun &R, uint32_t ret)
{
    havenTerr_0728(R);
    havenTerrPatch(R, 0x0990u);
    if (R.bail) return;
    havenTerr_0990(R);
    havenTerrPatch(R, 0x09d8u);
    if (R.bail) return;
    havenTerr_09d8(R);
    havenTerrPatch(R, 0x0a20u);
    if (R.bail) return;
    havenTerr_0a20(R);
    havenTerrPatch(R, 0x0a68u);
    if (R.bail) return;
    havenTerr_0a68(R);                          // JR vi15
    havenTerrRet(R, ret);
}

// 0x18a8: split into 4 children
inline void havenTerrSplit(HavenTerrRun &R, uint32_t ret)
{
    havenTerr_18a8(R);
    havenTerrPatch(R, 0x1a30u);
    if (R.bail) return;
    havenTerr_1a30(R);
    havenTerrPatch(R, 0x1bb0u);
    if (R.bail) return;
    havenTerr_1bb0(R);
    havenTerrPatch(R, 0x1d30u);
    if (R.bail) return;
    havenTerr_1d30(R);
    havenTerrPatch(R, 0x1eb0u);
    if (R.bail) return;
    havenTerr_1eb0(R);                          // JR vi15
    havenTerrRet(R, ret);
}

// 0x0438: patch routine (BAL vi15, 0x0438)
void havenTerrPatch(HavenTerrRun &R, uint32_t ret)
{
    if (R.bail)
        return;
    havenTerr_0438(R);
    if (!R.br) { havenTerr_0550(R); havenTerrRet(R, ret); return; } // culled
    havenTerr_0560(R);
    if (!R.br) { havenTerr_0580(R); havenTerrRet(R, ret); return; } // vi1 == 440
    havenTerr_0588(R);
    if (R.br) { havenTerrLeaf(R, ret); return; }
    havenTerr_05d0(R);
    if (!R.br)
        havenTerr_05e0(R);
    havenTerr_05e8(R);
    if (R.br)
    {
        havenTerr_0720(R);                      // q5.w == 0: jumped to 0x0720
        havenTerrSplitDeep(R, ret);
        return;
    }
    havenTerr_0718(R);                          // 0x0720 ran as delay slot
    if (!R.br)
        havenTerrSplitDeep(R, ret);             // vi14 >= 3: fell through to 0x0728
    else
        havenTerrSplit(R, ret);
}

inline thread_local std::vector<uint8_t> tHavenTerrSnap;
inline thread_local std::vector<uint8_t> tHavenTerrGif;
inline thread_local std::vector<uint32_t> tHavenTerrGifSizes;

bool havenNativeRunTerrain(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, GS &gs, PS2Memory *memory)
{
    VU1State &s = HV(m_state);
    if (s.pc != 0x0000u)
        return false;

    tHavenTerrSnap.assign(vuData, vuData + dataSize);
    tHavenTerrGif.clear();
    tHavenTerrGifSizes.clear();
    HavenTerrRun R;
    R.mem = vuData;
    R.ds = dataSize;
    R.gif = &tHavenTerrGif;
    R.gifSizes = &tHavenTerrGifSizes;
    for (int r = 0; r < 32; ++r)
        R.vf[r] = _mm_loadu_ps(s.vf[r]);
    R.acc = _mm_loadu_ps(s.acc);
    R.I = s.i;
    for (int r = 0; r < 16; ++r)
        R.vi[r] = s.vi[r];
    R.qLast = s.q;
    R.pLast = s.p;

    // 0x0000: B 0x00f0 (delay slot MOVE vf0, vf0)
    havenTerr_00f0(R);
    if (!R.br)
        havenTerr_0148(R);
    havenTerr_0150(R);                          // BAL vi15, 0x0438
    havenTerrPatch(R, 0x0330u);
    if (!R.bail)
    {
        havenTerr_0330(R);                      // XGKICK q760
        if (!R.br)
            havenTerr_0368(R);
        havenTerr_0430(R);                      // E bit + its delay slot
    }
    if (R.bail)
    {
        std::memcpy(vuData, tHavenTerrSnap.data(), dataSize);
        return false;
    }

    size_t off = 0;
    for (const uint32_t n : tHavenTerrGifSizes)
    {
        havenSubmitGifMaybeNative(gs, memory, tHavenTerrGif.data() + off, n);
        off += n;
    }
    for (int r = 1; r < 32; ++r)
        _mm_storeu_ps(s.vf[r], R.vf[r]);
    _mm_storeu_ps(s.acc, R.acc);
    s.i = R.I;
    for (int r = 1; r < 16; ++r)
        s.vi[r] = R.vi[r];
    s.q = R.qLast;
    s.p = R.pLast;
    s.pc = 0x0440u;
    s.ebit = true;
    return true;
}
