// haven-local: fast VU1 engine. Included at the end of ps2_vu1_core.cpp by
// tools/apply_runtime_patches.py.
//
// Same results, cycle for cycle, as VU1Interpreter::run() (the reference engine), but:
//  * instructions are decoded once per distinct instruction word (the reference engine
//    re-decodes all 2048 slots every time a microprogram upload changes VU1 code memory);
//  * register results are written straight into the register file. Every reader of a VF/VI/ACC
//    register stalls until the write would have landed, so nothing can observe the difference.
//    Flags, Q, P, stores and XGKICK keep the reference engine's exact per-cycle pipelines;
//  * cycles in which nothing can happen are skipped in one step;
//  * FMAC flags are worked out in double precision (exact for products), with the reference
//    engine's long double kept for the rare results right at the overflow/underflow limits.
// PS2X_VU1_REFERENCE=1 switches back to the reference engine (for comparing).
//
// It reaches the interpreter's private members through explicit-instantiation member pointers
// (standard C++), so ps2_vu1.h - which every recompiled game file includes - stays untouched.


#include <emmintrin.h> // haven-local: havenNorm4
#include <map>
namespace
{
    template <auto M, class Tag>
    struct HavenRob
    {
        friend constexpr auto havenSteal(Tag) { return M; }
    };
}
#define HAVEN_STEAL(name)                                              \
    namespace                                                          \
    {                                                                  \
        struct HavenTag_##name                                         \
        {                                                              \
            friend constexpr auto havenSteal(HavenTag_##name);         \
        };                                                             \
        template struct HavenRob<&VU1Interpreter::name, HavenTag_##name>; \
    }
HAVEN_STEAL(m_unit)
HAVEN_STEAL(m_state)
HAVEN_STEAL(m_cycle)
HAVEN_STEAL(m_flagPipeline)
HAVEN_STEAL(m_fdiv)
HAVEN_STEAL(m_efu)
HAVEN_STEAL(m_storePipeline)
HAVEN_STEAL(m_xgkick)
HAVEN_STEAL(m_vfReady)
HAVEN_STEAL(m_viReady)
HAVEN_STEAL(m_accReady)
HAVEN_STEAL(m_efuResourceReady)
HAVEN_STEAL(m_currentUpperInstruction)
HAVEN_STEAL(m_viBranchBackupValue)
HAVEN_STEAL(m_viBranchBackupReg)
HAVEN_STEAL(m_viBranchBackupValid)
HAVEN_STEAL(m_activeVuData)
HAVEN_STEAL(m_activeVuDataSize)
HAVEN_STEAL(m_stopRequested)
HAVEN_STEAL(m_pendingHaltD)
HAVEN_STEAL(m_pendingHaltT)
HAVEN_STEAL(decodeInstructionPair)
HAVEN_STEAL(execLower)
HAVEN_STEAL(applyDest)
HAVEN_STEAL(queueClip)
HAVEN_STEAL(reportReservedInstruction)
HAVEN_STEAL(progressXgkick)
HAVEN_STEAL(recordViWriteForBranch)
HAVEN_STEAL(microAddressMask)
#undef HAVEN_STEAL
#define HV(name) (vu.*havenSteal(HavenTag_##name{}))

namespace
{
    using HavenDecodedPair = std::decay_t<decltype((std::declval<VU1Interpreter &>().*havenSteal(HavenTag_decodeInstructionPair{}))(nullptr, 0u))>;
    using HavenUsage = decltype(HavenDecodedPair::upperUsage);
    using HavenVfAccess = decltype(HavenUsage::vfWrite);
    using HavenFlagEntry = std::decay_t<decltype((std::declval<VU1Interpreter &>().*havenSteal(HavenTag_m_flagPipeline{}))[0])>;
    using HavenScalarEntry = std::decay_t<decltype((std::declval<VU1Interpreter &>().*havenSteal(HavenTag_m_efu{}))[0])>;
    using HavenStoreEntry = std::decay_t<decltype((std::declval<VU1Interpreter &>().*havenSteal(HavenTag_m_storePipeline{}))[0])>;
    // VU1Interpreter's private constants / Pipeline enum values (ps2_vu1.h)
    constexpr uint32_t kHavenFmacLatency = 4u;
    constexpr uint32_t kHavenAccForwardLatency = 1u;
    constexpr uint32_t kHavenPairs = 0x4000u / 8u;
    constexpr int kHavenPipeNone = 0, kHavenPipeFdiv = 3, kHavenPipeEfu = 4, kHavenPipeBranch = 6, kHavenPipeXgkick = 7;

    struct HavenFastPair
    {
        uint64_t raw = 0;
        bool valid = false;
        HavenDecodedPair d{};
        uint8_t nReads = 0;
        uint8_t readReg[16]{};
        uint8_t readComp[16]{};
        uint16_t viRead = 0;
        uint8_t accRead = 0;
        uint8_t writtenVi = 0;
        uint8_t nMarks = 0;
        uint8_t markReg[8]{};
        uint8_t markComp[8]{};
        uint8_t markLat[8]{};
        uint16_t viMarkMask = 0;
        uint8_t viMarkLat = 0;
        uint8_t accMark = 0;
        bool trivial = false;
    };

    struct HavenFastState
    {
        std::array<HavenFastPair, kHavenPairs> pairs{};
        uint64_t nextCommit = 0;
        uint64_t writesDone = 0;
        // haven-local (speed): flag entries queued by havenFmac() are tracked in fmacMask so most
        // commits only look at those; anything else (Q, P, stores, clip/flag sets) sets
        // otherPending and gets the full scan.
        uint32_t fmacMask = 0;
        bool pendFlagOther = true; // flag entries not from havenFmac (clip, FSSET/FCSET), or unknown
        bool pendQP = true;        // Q (fdiv) / P (efu)
        bool pendStore = true;     // store pipeline
        // sequential mode: the MAC/status update of this pair's FMAC op, applied at the end of the pair
        bool seqFlagValid = false;
        uint32_t seqMac = 0, seqStatus = 0, seqSticky = 0;
    };

    HavenFastState &havenFastState(const VU1Interpreter *vu)
    {
        static std::mutex s_lock;
        static std::pair<const VU1Interpreter *, std::unique_ptr<HavenFastState>> s_states[8];
        std::lock_guard<std::mutex> guard(s_lock);
        for (auto &e : s_states)
            if (e.first == vu)
                return *e.second;
        for (auto &e : s_states)
            if (e.first == nullptr)
            {
                e.first = vu;
                e.second = std::make_unique<HavenFastState>();
                return *e.second;
            }
        static HavenFastState s_overflow; // more than 8 VU objects: never happens
        return s_overflow;
    }
}

namespace
{
    inline float havenNorm(float value)
    {
        // denormal -> signed zero, Inf/NaN -> signed max (branch-free: this runs for every operand lane)
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        const uint32_t e = bits & 0x7F800000u, sign = bits & 0x80000000u;
        const uint32_t isZero = 0u - static_cast<uint32_t>(e == 0u);
        const uint32_t isInf = 0u - static_cast<uint32_t>(e == 0x7F800000u);
        bits = (bits & ~(isZero | isInf)) | (sign & isZero) | ((sign | 0x7F7FFFFFu) & isInf);
        std::memcpy(&value, &bits, 4);
        return value;
    }
    // havenNorm() on 4 lanes at once (SSE2).
    inline void havenNorm4(const float *in, float *out)
    {
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(in));
        const __m128i e = _mm_and_si128(b, _mm_set1_epi32(0x7F800000));
        const __m128i sign = _mm_and_si128(b, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i isZero = _mm_cmpeq_epi32(e, _mm_setzero_si128());
        const __m128i isInf = _mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000));
        __m128i r = _mm_andnot_si128(_mm_or_si128(isZero, isInf), b);
        r = _mm_or_si128(r, _mm_and_si128(sign, isZero));
        r = _mm_or_si128(r, _mm_and_si128(_mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF)), isInf));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out), r);
    }

    // MAX / MINI compare the raw bits as sign + magnitude and pass them on unchanged (as PCSX2 does): denormals are not
    // flushed. The terrain program sends FTOI0 results (the alpha of fading land, 0-128) through MAXbc; flushed to 0 that
    // land was invisible except for two of its nine grid points.
    template <bool Max>
    inline void havenMinMax4(const float *a, const float *b, float *out)
    {
        const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i *>(a));
        const __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i *>(b));
        const __m128i bothNegative = _mm_srai_epi32(_mm_and_si128(x, y), 31);
        const __m128i xAbove = _mm_xor_si128(_mm_cmpgt_epi32(x, y), bothNegative); // equal bits: either one will do
        const __m128i takeX = Max ? xAbove : _mm_xor_si128(xAbove, _mm_set1_epi32(-1));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(out), _mm_or_si128(_mm_and_si128(takeX, x), _mm_andnot_si128(takeX, y)));
    }

    // normalizeFmacExactResult() for a result known in double. Falls back to long double when
    // the double is so close to a limit that the two could classify differently.
    template <typename Exact>
    inline uint8_t havenClassify(float &value, double d, Exact &&exactLd)
    {
        constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
        constexpr double kMin = static_cast<double>(std::numeric_limits<float>::min());
        const double m = std::fabs(d);
        if ((m > kMax * (1.0 - 0x1p-40) && m < kMax * (1.0 + 0x1p-40)) ||
            (m > kMin * (1.0 - 0x1p-40) && m < kMin * (1.0 + 0x1p-40)))
        {
            const long double x = exactLd();
            const bool negative = std::signbit(x);
            const long double mag = std::fabs(x);
            uint8_t flags = negative ? 0x2u : 0u;
            uint32_t bits = negative ? 0x80000000u : 0u;
            if (mag == 0.0L) { flags |= 0x1u; std::memcpy(&value, &bits, 4); }
            else if (mag > static_cast<long double>(std::numeric_limits<float>::max())) { flags |= 0x8u; bits |= 0x7F7FFFFFu; std::memcpy(&value, &bits, 4); }
            else if (mag < static_cast<long double>(std::numeric_limits<float>::min())) { flags |= 0x5u; std::memcpy(&value, &bits, 4); }
            return flags;
        }
        const bool negative = std::signbit(d);
        uint8_t flags = negative ? 0x2u : 0u;
        uint32_t bits = negative ? 0x80000000u : 0u;
        if (m == 0.0) { flags |= 0x1u; std::memcpy(&value, &bits, 4); }
        else if (m > kMax) { flags |= 0x8u; bits |= 0x7F7FFFFFu; std::memcpy(&value, &bits, 4); }
        else if (m < kMin) { flags |= 0x5u; std::memcpy(&value, &bits, 4); }
        return flags;
    }

    inline int32_t havenFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    bool havenVu1ReferenceEngine()
    {
        static const bool reference = []
        {
            const char *v = std::getenv("PS2X_VU1_REFERENCE");
            return v != nullptr && v[0] != '0';
        }();
        return reference;
    }
}

// Lane operation kinds for havenFmac().
enum : uint8_t
{
    kHavenOpAdd,  // a + b
    kHavenOpSub,  // a - b
    kHavenOpMul,  // a * b
    kHavenOpMadd, // acc + a * b
    kHavenOpMsub, // acc - a * b
};

// Lane result + exact flag classification for one FMAC op (one instantiation per kind).
template <uint8_t Kind>
static inline void havenFmacLanes(uint8_t dest, const float *a, const float *b, const float *c,
                                  bool productSticky, bool zeroW, float *result,
                                  uint32_t &macOut, uint32_t &statusOut, uint32_t &stickyOut)
{
    uint32_t mac = 0u, status = 0u, sticky = 0u;
    for (uint32_t l = 0; l < 4u; ++l)
    {
        const float x = a[l], y = b[l], z = c[l];
        if constexpr (Kind == kHavenOpAdd) result[l] = x + y;
        else if constexpr (Kind == kHavenOpSub) result[l] = x - y;
        else if constexpr (Kind == kHavenOpMul) result[l] = x * y;
        else if constexpr (Kind == kHavenOpMadd) result[l] = z + x * y;
        else result[l] = z - x * y;
    }
    if (zeroW)
        result[3] = 0.0f;
    for (uint32_t l = 0; l < 4u; ++l)
    {
        const uint32_t lane = 8u >> l;
        if ((dest & lane) == 0u)
            continue;
        const float x = a[l], y = b[l], z = c[l];
        uint32_t f;
        if (zeroW && l == 3u)
            f = havenClassify(result[l], 0.0, [] { return 0.0L; });
        else
        {
            double d;
            if constexpr (Kind == kHavenOpAdd) d = static_cast<double>(x) + static_cast<double>(y);
            else if constexpr (Kind == kHavenOpSub) d = static_cast<double>(x) - static_cast<double>(y);
            else if constexpr (Kind == kHavenOpMul) d = static_cast<double>(x) * static_cast<double>(y);
            else if constexpr (Kind == kHavenOpMadd) d = static_cast<double>(z) + static_cast<double>(x) * static_cast<double>(y);
            else d = static_cast<double>(z) - static_cast<double>(x) * static_cast<double>(y);
            f = havenClassify(result[l], d, [&]
                              {
                                  const long double X = x, Y = y, Z = z;
                                  if constexpr (Kind == kHavenOpAdd) return X + Y;
                                  else if constexpr (Kind == kHavenOpSub) return X - Y;
                                  else if constexpr (Kind == kHavenOpMul) return X * Y;
                                  else if constexpr (Kind == kHavenOpMadd) return Z + X * Y;
                                  else return Z - X * Y; });
        }
        if (productSticky)
        {
            float product = x * y;
            sticky |= havenClassify(product, static_cast<double>(x) * static_cast<double>(y),
                                    [&] { return static_cast<long double>(x) * static_cast<long double>(y); }) & 0xFu;
        }
        if (f & 0x1u) mac |= lane;
        if (f & 0x2u) mac |= lane << 4;
        if (f & 0x4u) mac |= lane << 8;
        if (f & 0x8u) mac |= lane << 12;
        status |= f;
    }
    macOut = mac;
    statusOut = status;
    stickyOut = sticky;
}

// Shared tail of every flag-setting FMAC op (normalizeFmacResult + updateFmacFlags +
// calculateFmacProductSticky + applyDest of the reference engine). a/b: operands as the
// reference engine sees them (normalized); c: accumulator lanes. The product-sum sticky flags
// come from a*b. zeroW: OPMULA/OPMSUB force the W result to an exact 0.
// Flags: 0 = not observable (value only), 1 = queued like the reference engine, 2 = sequential mode
template <int Flags = 1>
__attribute__((always_inline)) static inline void havenFmac(VU1Interpreter &vu, HavenFastState &st, float *dst, uint8_t dest, uint8_t kind,
                               const float *a, const float *b, const float *c,
                               bool productSticky, bool zeroW,
                               const float *, const float *)
{
    float result[4];
    if constexpr (!Flags)
    {
        // haven-local (AOT): nobody can observe this op's MAC/status flags (see vu1aot's flag
        // liveness pass), so only the value is needed: the round-toward-zero result with
        // denormals flushed to a signed zero, exactly what havenClassify() leaves in it.
        for (uint32_t l = 0; l < 4u; ++l)
        {
            const float x = a[l], y = b[l], z = c[l];
            float r;
            switch (kind)
            {
            case kHavenOpAdd: r = x + y; break;
            case kHavenOpSub: r = x - y; break;
            case kHavenOpMul: r = x * y; break;
            case kHavenOpMadd: r = z + x * y; break;
            default: r = z - x * y; break;
            }
            result[l] = r;
        }
        havenNorm4(result, result);
        if (zeroW)
            result[3] = 0.0f;
        HV(applyDest)(dst, result, dest);
        return;
    }
    uint32_t mac, status, sticky;
    switch (kind)
    {
    case kHavenOpAdd: havenFmacLanes<kHavenOpAdd>(dest, a, b, c, productSticky, zeroW, result, mac, status, sticky); break;
    case kHavenOpSub: havenFmacLanes<kHavenOpSub>(dest, a, b, c, productSticky, zeroW, result, mac, status, sticky); break;
    case kHavenOpMul: havenFmacLanes<kHavenOpMul>(dest, a, b, c, productSticky, zeroW, result, mac, status, sticky); break;
    case kHavenOpMadd: havenFmacLanes<kHavenOpMadd>(dest, a, b, c, productSticky, zeroW, result, mac, status, sticky); break;
    default: havenFmacLanes<kHavenOpMsub>(dest, a, b, c, productSticky, zeroW, result, mac, status, sticky); break;
    }
    if constexpr (Flags == 2)
    {
        if (dest != 0u)
        {
            st.seqFlagValid = true;
            st.seqMac = mac;
            st.seqStatus = status;
            st.seqSticky = sticky;
        }
        HV(applyDest)(dst, result, dest);
        return;
    }
    if (dest != 0u)
    {
        HavenFlagEntry *entry = nullptr;
        uint32_t entryIndex = 0;
        for (HavenFlagEntry &candidate : HV(m_flagPipeline))
        {
            if (!candidate.valid) { entry = &candidate; break; }
            ++entryIndex;
        }
        if (!entry)
            HV(reportReservedInstruction)(true, 0xFFFFFFFFu);
        else
        {
            *entry = {};
            entry->valid = true;
            entry->issueCycle = HV(m_cycle);
            entry->readyCycle = HV(m_cycle) + kHavenFmacLatency;
            if (entry->readyCycle < st.nextCommit)
                st.nextCommit = entry->readyCycle;
            entry->mac = mac;
            entry->status = status;
            entry->extraSticky = sticky;
            entry->writesMac = true;
            entry->writesStatus = true;
            st.fmacMask |= 1u << entryIndex;
        }
    }
    HV(applyDest)(dst, result, dest);
}

template <int Flags = 1>
__attribute__((always_inline)) static inline void execUpperFast(VU1Interpreter &vu, HavenFastState &st, uint32_t instr)
{
    HV(m_currentUpperInstruction) = instr;
    if ((instr & 0x3Cu) == 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        if (special == 0x2Fu || special == 0x30u)
            return; // NOP
    }
    const uint8_t dest = DEST(instr);
    const uint8_t ft = FT(instr);
    const uint8_t fs = FS(instr);
    const uint8_t fd = FD(instr);
    const uint8_t op = instr & 0x3F;

    float *vd = HV(m_state).vf[fd];
    alignas(16) float vs[4], vt[4], acc[4];
    havenNorm4(HV(m_state).vf[fs], vs);
    havenNorm4(HV(m_state).vf[ft], vt);
    havenNorm4(HV(m_state).acc, acc);
    const float q = havenNorm(HV(m_state).q);
    const float i = havenNorm(HV(m_state).i);
    float splat[4];
    float result[4];
    const auto fill = [&](float v) { splat[0] = splat[1] = splat[2] = splat[3] = v; };

    if (op < 0x3Cu)
    {
        if (op < 0x10u) // ADDbc SUBbc MADDbc MSUBbc
        {
            fill(havenNorm(vt[op & 3u]));
            const uint8_t kinds[4] = {kHavenOpAdd, kHavenOpSub, kHavenOpMadd, kHavenOpMsub};
            const bool ps = op >= 0x08u;
            havenFmac<Flags>(vu, st, vd, dest, kinds[op >> 2], vs, splat, acc, ps, false, vs, splat);
            return;
        }
        if (op < 0x18u) // MAXbc MINIbc
        {
            fill(HV(m_state).vf[ft][op & 3u]);
            if (op < 0x14u) havenMinMax4<true>(HV(m_state).vf[fs], splat, result);
            else havenMinMax4<false>(HV(m_state).vf[fs], splat, result);
            HV(applyDest)(vd, result, dest);
            return;
        }
        if (op < 0x1Cu) // MULbc
        {
            fill(havenNorm(vt[op & 3u]));
            havenFmac<Flags>(vu, st, vd, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat);
            return;
        }
        switch (op)
        {
        case 0x1C: fill(q); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat); return;
        case 0x1D: fill(HV(m_state).i); havenMinMax4<true>(HV(m_state).vf[fs], splat, result); HV(applyDest)(vd, result, dest); return;
        case 0x1E: fill(i); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat); return;
        case 0x1F: fill(HV(m_state).i); havenMinMax4<false>(HV(m_state).vf[fs], splat, result); HV(applyDest)(vd, result, dest); return;
        case 0x20: fill(q); havenFmac<Flags>(vu, st, vd, dest, kHavenOpAdd, vs, splat, acc, false, false, vs, splat); return;
        case 0x21: fill(q); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMadd, vs, splat, acc, true, false, vs, splat); return;
        case 0x22: fill(i); havenFmac<Flags>(vu, st, vd, dest, kHavenOpAdd, vs, splat, acc, false, false, vs, splat); return;
        case 0x23: fill(i); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMadd, vs, splat, acc, true, false, vs, splat); return;
        case 0x24: fill(q); havenFmac<Flags>(vu, st, vd, dest, kHavenOpSub, vs, splat, acc, false, false, vs, splat); return;
        case 0x25: fill(q); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMsub, vs, splat, acc, true, false, vs, splat); return;
        case 0x26: fill(i); havenFmac<Flags>(vu, st, vd, dest, kHavenOpSub, vs, splat, acc, false, false, vs, splat); return;
        case 0x27: fill(i); havenFmac<Flags>(vu, st, vd, dest, kHavenOpMsub, vs, splat, acc, true, false, vs, splat); return;
        case 0x28: havenFmac<Flags>(vu, st, vd, dest, kHavenOpAdd, vs, vt, acc, false, false, vs, vt); return;
        case 0x29: havenFmac<Flags>(vu, st, vd, dest, kHavenOpMadd, vs, vt, acc, true, false, vs, vt); return;
        case 0x2A: havenFmac<Flags>(vu, st, vd, dest, kHavenOpMul, vs, vt, acc, false, false, vs, vt); return;
        case 0x2B: havenMinMax4<true>(HV(m_state).vf[fs], HV(m_state).vf[ft], result); HV(applyDest)(vd, result, dest); return;
        case 0x2C: havenFmac<Flags>(vu, st, vd, dest, kHavenOpSub, vs, vt, acc, false, false, vs, vt); return;
        case 0x2D: havenFmac<Flags>(vu, st, vd, dest, kHavenOpMsub, vs, vt, acc, true, false, vs, vt); return;
        case 0x2E: // OPMSUB
        {
            const float l[4] = {vs[1], vs[2], vs[0], vs[3]};
            const float r[4] = {vt[2], vt[0], vt[1], vt[3]};
            havenFmac<Flags>(vu, st, vd, dest, kHavenOpMsub, l, r, acc, true, true, l, r);
            return;
        }
        case 0x2F: havenMinMax4<false>(HV(m_state).vf[fs], HV(m_state).vf[ft], result); HV(applyDest)(vd, result, dest); return;
        default: HV(reportReservedInstruction)(true, instr); return;
        }
    }

    const uint8_t sp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
    float *vtDest = HV(m_state).vf[ft];
    float *accDst = HV(m_state).acc;
    if (sp < 0x10u) // ADDAbc SUBAbc MADDAbc MSUBAbc
    {
        fill(havenNorm(vt[sp & 3u]));
        const uint8_t kinds[4] = {kHavenOpAdd, kHavenOpSub, kHavenOpMadd, kHavenOpMsub};
        havenFmac<Flags>(vu, st, accDst, dest, kinds[sp >> 2], vs, splat, acc, sp >= 0x08u, false, vs, splat);
        return;
    }
    switch (sp)
    {
    case 0x10: case 0x11: case 0x12: case 0x13:
    {
        for (int c = 0; c < 4; c++)
        {
            int32_t iv;
            std::memcpy(&iv, &HV(m_state).vf[fs][c], 4);
            switch (sp)
            {
            case 0x10: result[c] = static_cast<float>(iv); break;
            case 0x11: result[c] = static_cast<float>(iv) / 16.0f; break;
            case 0x12: result[c] = static_cast<float>(iv) / 4096.0f; break;
            default: result[c] = static_cast<float>(iv) / 32768.0f; break;
            }
        }
        HV(applyDest)(vtDest, result, dest);
        return;
    }
    case 0x14: case 0x15: case 0x16: case 0x17:
    {
        static constexpr float scales[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        for (int c = 0; c < 4; c++)
        {
            const int32_t iv = havenFloatToInt(vs[c], scales[sp & 3u]);
            std::memcpy(&result[c], &iv, 4);
        }
        HV(applyDest)(vtDest, result, dest);
        return;
    }
    case 0x18: case 0x19: case 0x1A: case 0x1B:
        fill(havenNorm(vt[sp & 3u]));
        havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat);
        return;
    case 0x1C: fill(q); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat); return;
    case 0x1D: for (int c = 0; c < 4; c++) result[c] = std::fabs(vs[c]); HV(applyDest)(vtDest, result, dest); return;
    case 0x1E: fill(i); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMul, vs, splat, acc, false, false, vs, splat); return;
    case 0x1F: // CLIP (verbatim from execUpper)
    {
        uint32_t wBits = 0u;
        std::memcpy(&wBits, &HV(m_state).vf[ft][3], sizeof(wBits));
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        const auto exceeds = [limit](float value, uint32_t signMask)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &value, sizeof(bits));
            bits ^= signMask;
            int32_t ordered = 0;
            std::memcpy(&ordered, &bits, sizeof(ordered));
            return ordered > limit;
        };
        uint32_t flags = 0u;
        if (exceeds(HV(m_state).vf[fs][0], 0x00000000u)) flags |= 0x01u;
        if (exceeds(HV(m_state).vf[fs][0], 0x80000000u)) flags |= 0x02u;
        if (exceeds(HV(m_state).vf[fs][1], 0x00000000u)) flags |= 0x04u;
        if (exceeds(HV(m_state).vf[fs][1], 0x80000000u)) flags |= 0x08u;
        if (exceeds(HV(m_state).vf[fs][2], 0x00000000u)) flags |= 0x10u;
        if (exceeds(HV(m_state).vf[fs][2], 0x80000000u)) flags |= 0x20u;
        HV(queueClip)(flags);
        return;
    }
    case 0x20: fill(q); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpAdd, vs, splat, acc, false, false, vs, splat); return;
    case 0x21: fill(q); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMadd, vs, splat, acc, true, false, vs, splat); return;
    case 0x22: fill(i); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpAdd, vs, splat, acc, false, false, vs, splat); return;
    case 0x23: fill(i); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMadd, vs, splat, acc, true, false, vs, splat); return;
    case 0x24: fill(q); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpSub, vs, splat, acc, false, false, vs, splat); return;
    case 0x25: fill(q); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMsub, vs, splat, acc, true, false, vs, splat); return;
    case 0x26: fill(i); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpSub, vs, splat, acc, false, false, vs, splat); return;
    case 0x27: fill(i); havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMsub, vs, splat, acc, true, false, vs, splat); return;
    case 0x28: havenFmac<Flags>(vu, st, accDst, dest, kHavenOpAdd, vs, vt, acc, false, false, vs, vt); return;
    case 0x29: havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMadd, vs, vt, acc, true, false, vs, vt); return;
    case 0x2A: havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMul, vs, vt, acc, false, false, vs, vt); return;
    case 0x2C: havenFmac<Flags>(vu, st, accDst, dest, kHavenOpSub, vs, vt, acc, false, false, vs, vt); return;
    case 0x2D: havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMsub, vs, vt, acc, true, false, vs, vt); return;
    case 0x2E: // OPMULA
    {
        const float l[4] = {vs[1], vs[2], vs[0], vs[3]};
        const float r[4] = {vt[2], vt[0], vt[1], vt[3]};
        havenFmac<Flags>(vu, st, accDst, dest, kHavenOpMul, l, r, acc, false, true, l, r);
        return;
    }
    case 0x2F:
    case 0x30:
        return;
    default:
        HV(reportReservedInstruction)(true, instr);
        return;
    }
}

static const HavenFastPair &havenFetch(VU1Interpreter &vu, HavenFastState &st, const uint8_t *vuCode, uint32_t pc)
{
    uint64_t raw;
    std::memcpy(&raw, vuCode + pc, 8);
    HavenFastPair &fp = st.pairs[(pc >> 3) & (kHavenPairs - 1u)];
    if (fp.valid && fp.raw == raw)
        return fp;
    fp = {};
    fp.raw = raw;
    fp.valid = true;
    fp.d = HV(decodeInstructionPair)(vuCode, pc);
    const HavenUsage *usages[2] = {&fp.d.upperUsage, &fp.d.lowerUsage};
    for (const HavenUsage *u : usages)
    {
        for (uint32_t k = 0; k < u->vfReadCount; ++k)
            for (uint32_t c = 0; c < 4u; ++c)
                if ((u->vfRead[k].lanes & laneForComponent(c)) != 0u && fp.nReads < 16u)
                {
                    fp.readReg[fp.nReads] = u->vfRead[k].reg;
                    fp.readComp[fp.nReads] = static_cast<uint8_t>(c);
                    ++fp.nReads;
                }
        fp.viRead |= u->viRead & 0xFFFEu;
        fp.accRead |= u->accRead;
    }
    for (uint32_t reg = 1; reg < 16u; ++reg)
        if ((fp.d.lowerUsage.viWrite & (1u << reg)) != 0u)
        {
            fp.writtenVi = static_cast<uint8_t>(reg);
            break;
        }
    // markPairWrites(), precomputed: lower VF lanes, then upper VF lanes, then VI, then ACC
    const auto lat = [](const HavenUsage &u, bool vi)
    {
        const uint8_t specific = vi ? u.viLatency : u.vfLatency;
        return static_cast<uint8_t>(specific != 0u ? specific : u.latency);
    };
    const HavenVfAccess lw = fp.d.lowerUsage.vfWrite;
    if (lw.reg != 0u && fp.d.suppressedLowerVf != lw.reg)
        for (uint32_t c = 0; c < 4u; ++c)
            if ((lw.lanes & laneForComponent(c)) != 0u)
            {
                fp.markReg[fp.nMarks] = lw.reg; fp.markComp[fp.nMarks] = static_cast<uint8_t>(c);
                fp.markLat[fp.nMarks++] = lat(fp.d.lowerUsage, false);
            }
    const HavenVfAccess uw = fp.d.upperUsage.vfWrite;
    if (uw.reg != 0u)
        for (uint32_t c = 0; c < 4u; ++c)
            if ((uw.lanes & laneForComponent(c)) != 0u)
            {
                fp.markReg[fp.nMarks] = uw.reg; fp.markComp[fp.nMarks] = static_cast<uint8_t>(c);
                fp.markLat[fp.nMarks++] = lat(fp.d.upperUsage, false);
            }
    fp.viMarkMask = fp.d.lowerUsage.viWrite & 0xFFFEu;
    fp.viMarkLat = lat(fp.d.lowerUsage, true);
    fp.accMark = fp.d.upperUsage.accWrite;
    // a pair that provably does nothing but take a cycle (NOP upper, "move.(no lanes) vf0, vf0" lower)
    const uint8_t usp = static_cast<uint8_t>((fp.d.upper & 0x3u) | ((fp.d.upper >> 4) & 0x7Cu));
    fp.trivial = !fp.d.iBit && (fp.d.upper & 0x3Cu) == 0x3Cu && (usp == 0x2Fu || usp == 0x30u) &&
                 fp.d.lower == 0x8000033Cu && !fp.d.eBit && !fp.d.dBit && !fp.d.tBit &&
                 fp.nReads == 0u && fp.viRead == 0u && fp.accRead == 0u && fp.nMarks == 0u &&
                 fp.viMarkMask == 0u && fp.accMark == 0u && fp.writtenVi == 0u &&
                 static_cast<int>(fp.d.lowerUsage.pipeline) == kHavenPipeNone && !fp.d.lowerUsage.waitQ && !fp.d.lowerUsage.waitP;
    return fp;
}

static uint64_t havenFastReady(VU1Interpreter &vu, const HavenFastPair &fp)
{
    uint64_t ready = HV(m_cycle);
    for (uint32_t k = 0; k < fp.nReads; ++k)
        ready = std::max(ready, HV(m_vfReady)[fp.readReg[k]][fp.readComp[k]]);
    for (uint32_t m = fp.viRead; m != 0u; m &= m - 1u)
        ready = std::max(ready, HV(m_viReady)[static_cast<uint32_t>(__builtin_ctz(m))]);
    if (fp.accRead)
        for (uint32_t c = 0; c < 4u; ++c)
            if ((fp.accRead & laneForComponent(c)) != 0u)
                ready = std::max(ready, HV(m_accReady)[c]);
    const HavenUsage &lu = fp.d.lowerUsage;
    if (static_cast<int>(lu.pipeline) == kHavenPipeFdiv && HV(m_fdiv).valid)
        ready = std::max(ready, HV(m_fdiv).readyCycle);
    if (static_cast<int>(lu.pipeline) == kHavenPipeEfu)
        ready = std::max(ready, HV(m_efuResourceReady));
    if (lu.waitQ && HV(m_fdiv).valid)
        ready = std::max(ready, HV(m_fdiv).readyCycle);
    if (lu.waitP)
        for (const HavenScalarEntry &entry : HV(m_efu))
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    if (static_cast<int>(lu.pipeline) == kHavenPipeXgkick && HV(m_xgkick).active)
        ready = std::max(ready, HV(m_cycle) + 1u);
    return ready;
}

// commitReadyPipelines() for the pipelines the fast engine still queues.
static inline void havenFastCommitFlag(VU1Interpreter &vu, HavenFlagEntry &entry)
{
    if (entry.writesMac)
        HV(m_state).mac = entry.mac;
    if (entry.writesStatus)
    {
        const uint32_t current = entry.status & 0xFu;
        HV(m_state).status = (HV(m_state).status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
    }
    if (entry.writesSticky)
        HV(m_state).status = (HV(m_state).status & 0x03Fu) | (entry.status & 0xFC0u);
    if (entry.writesClip)
        HV(m_state).clip = entry.clip;
    entry.valid = false;
}

__attribute__((noinline)) static void havenFastCommitSlow(VU1Interpreter &vu, HavenFastState &st);
// haven-local (speed): the common "nothing due yet" case stays inline in every caller.
static inline void havenFastCommit(VU1Interpreter &vu, HavenFastState &st)
{
    if (HV(m_cycle) < st.nextCommit)
        return;
    havenFastCommitSlow(vu, st);
}
__attribute__((noinline)) static void havenFastCommitSlow(VU1Interpreter &vu, HavenFastState &st)
{
    // Same commits, in the same order, as the reference engine's pipeline scan; categories that
    // can't hold anything (see the pend* bits in HavenFastState) are skipped.
    uint64_t next = ~0ull;
    if (st.pendFlagOther)
    {
        uint32_t flagMask = 0, flagIndex = 0;
        for (HavenFlagEntry &entry : HV(m_flagPipeline))
        {
            const uint32_t thisIndex = flagIndex++;
            if (!entry.valid)
                continue;
            if (entry.readyCycle > HV(m_cycle))
            {
                flagMask |= 1u << thisIndex;
                if (entry.readyCycle < next) next = entry.readyCycle;
                continue;
            }
            havenFastCommitFlag(vu, entry);
        }
        st.fmacMask = flagMask;
        st.pendFlagOther = flagMask != 0u;
    }
    else
    {
        for (uint32_t m = st.fmacMask; m != 0u; m &= m - 1u)
        {
            const uint32_t k = static_cast<uint32_t>(__builtin_ctz(m));
            HavenFlagEntry &entry = HV(m_flagPipeline)[k];
            if (!entry.valid) { st.fmacMask &= ~(1u << k); continue; }
            if (entry.readyCycle > HV(m_cycle)) { if (entry.readyCycle < next) next = entry.readyCycle; continue; }
            havenFastCommitFlag(vu, entry);
            st.fmacMask &= ~(1u << k);
        }
    }
    if (st.pendQP)
    {
        bool any = false;
        if (HV(m_fdiv).valid)
        {
            if (HV(m_fdiv).readyCycle <= HV(m_cycle))
            {
                HV(m_state).q = HV(m_fdiv).value;
                const uint32_t currentDi = HV(m_fdiv).statusDi & 0x30u;
                HV(m_state).status = (HV(m_state).status & 0xFCFu) | currentDi | (currentDi << 6);
                HV(m_fdiv) = {};
            }
            else
            {
                any = true;
                if (HV(m_fdiv).readyCycle < next) next = HV(m_fdiv).readyCycle;
            }
        }
        for (HavenScalarEntry &entry : HV(m_efu))
        {
            if (!entry.valid)
                continue;
            if (entry.readyCycle <= HV(m_cycle))
            {
                HV(m_state).p = entry.value;
                entry = {};
            }
            else
            {
                any = true;
                if (entry.readyCycle < next) next = entry.readyCycle;
            }
        }
        st.pendQP = any;
    }
    if (st.pendStore)
    {
        bool any = false;
        for (HavenStoreEntry &store : HV(m_storePipeline))
        {
            if (!store.valid)
                continue;
            if (store.readyCycle > HV(m_cycle))
            {
                any = true;
                if (store.readyCycle < next) next = store.readyCycle;
                continue;
            }
            if (HV(m_activeVuData) && store.address + 16u <= HV(m_activeVuDataSize))
            {
                uint32_t words[4];
                std::memcpy(words, HV(m_activeVuData) + store.address, sizeof(words));
                for (uint32_t c = 0; c < 4u; ++c)
                    if ((store.laneMask & laneForComponent(c)) != 0u)
                        words[c] = store.words[c];
                std::memcpy(HV(m_activeVuData) + store.address, words, sizeof(words));
            }
            store.valid = false;
        }
        st.pendStore = any;
    }
    st.nextCommit = next;
}

static void havenFastAdvanceTo(VU1Interpreter &vu, HavenFastState &st, uint64_t target)
{
    while (HV(m_cycle) < target)
    {
        if (!HV(m_xgkick).active && st.nextCommit >= target)
        {
            // Nothing commits and PATH1 is idle until target: skip straight there.
            HV(m_cycle) = target;
            HV(m_state).cycles = HV(m_cycle);
            havenFastCommit(vu, st); // anything that becomes ready exactly at target
            break;
        }
        ++HV(m_cycle);
        HV(m_state).cycles = HV(m_cycle);
        havenFastCommit(vu, st);
        if (HV(m_xgkick).active) HV(progressXgkick)();
    }
}

// haven-local: sequential mode - everything queued so far lands now (Q, P, flags, stores, a running
// XGKICK), in the order the pipelines would commit it.
static void havenSeqSettleSlow(VU1Interpreter &vu, HavenFastState &st)
{
    const uint64_t now = HV(m_cycle);
    HV(m_cycle) = ~0ull >> 2;
    st.pendFlagOther = st.pendQP = st.pendStore = true;
    havenFastCommitSlow(vu, st);
    HV(m_cycle) = now;
    st.nextCommit = ~0ull;
    if (HV(m_xgkick).active)
    {
        HV(m_xgkick).cycleCredit = 1u << 30;
        HV(progressXgkick)();
    }
}
static inline void havenSeqStore(VU1Interpreter &vu, uint8_t *vuData, uint32_t dataSize, uint32_t addr, const float *vf, uint8_t laneMask)
{
    // what the store pipeline commit does, right away (nothing else in the pair touches memory)
    addr &= (dataSize - 1u);
    if (addr + 16u > dataSize)
        return;
    uint32_t words[4], value[4];
    std::memcpy(words, vuData + addr, 16);
    std::memcpy(value, vf, 16);
    for (uint32_t c = 0; c < 4u; ++c)
        if ((laneMask & laneForComponent(c)) != 0u)
            words[c] = value[c];
    std::memcpy(vuData + addr, words, 16);
    (void)vu;
}
static inline void havenSeqFlags(VU1Interpreter &vu, HavenFastState &st)
{
    if (!st.seqFlagValid)
        return;
    st.seqFlagValid = false;
    HV(m_state).mac = st.seqMac;
    const uint32_t current = st.seqStatus & 0xFu;
    HV(m_state).status = (HV(m_state).status & 0xFF0u) | current | ((current | st.seqSticky) << 6);
}
static inline void havenSeqSettle(VU1Interpreter &vu, HavenFastState &st)
{
    if (st.nextCommit != ~0ull || HV(m_xgkick).active)
        havenSeqSettleSlow(vu, st);
}

static bool havenFastPending(VU1Interpreter &vu, HavenFastState &st)
{
    if (HV(m_fdiv).valid || HV(m_xgkick).active || HV(m_cycle) < st.writesDone)
        return true;
    for (const HavenScalarEntry &e : HV(m_efu))
        if (e.valid) return true;
    for (const HavenFlagEntry &e : HV(m_flagPipeline))
        if (e.valid) return true;
    for (const HavenStoreEntry &e : HV(m_storePipeline))
        if (e.valid) return true;
    return false;
}

namespace
{
    // PS2X_PERF_LOG: every 5 s, which VU1 programs took the host time. A program is keyed by its
    // start pc plus the instruction pair at 0x1900 (Haven swaps its renderers in at 0x1800).
    struct HavenProgStat
    {
        uint32_t startPc = 0;
        uint64_t fingerprint = 0;
        uint64_t runs = 0, vuCycles = 0, hostNs = 0, gifNs = 0, gifBytes = 0;
    };
    struct HavenProfiler
    {
        std::mutex lock;
        HavenProgStat stats[64];
        std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
        uint64_t totalNs = 0;
    };
    bool havenPerfLog()
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        return on;
    }
    void havenProfileRun(uint32_t startPc, uint64_t fingerprint, uint64_t cycles, uint64_t ns, uint64_t gifNs, uint64_t gifBytes)
    {
        static HavenProfiler p;
        std::lock_guard<std::mutex> guard(p.lock);
        p.totalNs += ns;
        HavenProgStat *slot = nullptr;
        for (HavenProgStat &st : p.stats)
            if (st.runs != 0 && st.startPc == startPc && st.fingerprint == fingerprint) { slot = &st; break; }
        if (!slot)
            for (HavenProgStat &st : p.stats)
                if (st.runs == 0) { slot = &st; slot->startPc = startPc; slot->fingerprint = fingerprint; break; }
        if (slot)
        {
            ++slot->runs;
            slot->vuCycles += cycles;
            slot->hostNs += ns;
            slot->gifNs += gifNs;
            slot->gifBytes += gifBytes;
        }
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - p.lastReport).count();
        if (secs < 5.0)
            return;
        HavenProgStat *order[64];
        int n = 0;
        for (HavenProgStat &st : p.stats)
            if (st.runs) order[n++] = &st;
        std::sort(order, order + n, [](const HavenProgStat *a, const HavenProgStat *b) { return a->hostNs > b->hostNs; });
        std::fprintf(stderr, "[haven-vu1prof] %.1f s, VU1 host time %.0f ms/s, %d programs; top:\n", secs, p.totalNs / 1e6 / secs, n);
        for (int k = 0; k < n && k < 8; ++k)
        {
            const HavenProgStat &st = *order[k];
            std::fprintf(stderr, "[haven-vu1prof]   start=0x%04x id=%016llx  %5.1f%%  runs/s=%7.0f  vu-cycles/run=%8.0f  host-us/run=%7.1f  of which gs-submit-us=%7.1f  gif-bytes/run=%7.0f\n",
                         st.startPc, static_cast<unsigned long long>(st.fingerprint), 100.0 * st.hostNs / (p.totalNs ? p.totalNs : 1),
                         st.runs / secs, static_cast<double>(st.vuCycles) / st.runs, st.hostNs / 1e3 / st.runs,
                         st.gifNs / 1e3 / st.runs, static_cast<double>(st.gifBytes) / st.runs);
        }
        for (HavenProgStat &st : p.stats)
            st = {};
        p.totalNs = 0;
        p.lastReport = now;
    }
}

// haven-local: VU1 input capture (armed by F9 together with the GS recorder). Every VU1 program run's
// starting registers, data memory and (once per distinct program image) code memory go to
// vu1_capture_N.bin, so a program's output can be reproduced and checked outside the game.
std::atomic<int> g_havenVu1Capture{0};
namespace
{
    struct HavenVu1CaptureFile
    {
        FILE *file = nullptr;
        uint32_t runs = 0;
        uint64_t bytes = 0;
        std::vector<uint64_t> codeHashes;
        std::map<std::pair<uint64_t, uint32_t>, uint32_t> perProgram; // (code hash, start pc) -> runs kept
        std::chrono::steady_clock::time_point started;
    };

    void havenVu1CaptureRun(const VU1State &state, const uint8_t *code, uint32_t codeSize, const uint8_t *data, uint32_t dataSize)
    {
        static HavenVu1CaptureFile c;
        static int index = 0;
        if (g_havenVu1Capture.load(std::memory_order_relaxed) == 0)
            return;
        if (!c.file)
        {
            char name[64];
            std::snprintf(name, sizeof(name), "vu1_capture_%d.bin", ++index);
            c.file = std::fopen(name, "wb");
            if (!c.file)
            {
                g_havenVu1Capture.store(0);
                return;
            }
            static char captureBuffer[1024 * 1024];
            std::setvbuf(c.file, captureBuffer, _IOFBF, sizeof captureBuffer);
            c.runs = 0;
            c.bytes = 0;
            c.codeHashes.clear();
            c.perProgram.clear();
            c.started = std::chrono::steady_clock::now();
            const uint32_t header[4] = {0x31555648u /* HVU1 */, 1u, static_cast<uint32_t>(sizeof(VU1State)), 0u};
            std::fwrite(header, sizeof(header), 1, c.file);
            std::fprintf(stderr, "[haven-vu1cap] capturing VU1 program inputs to %s\n", name);
        }
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t i = 0; i + 8u <= codeSize; i += 8u)
        {
            uint64_t w;
            std::memcpy(&w, code + i, 8);
            hash = (hash ^ w) * 1099511628211ull;
        }
        // haven-local: keep at most 200 runs per program (code image + start pc) so a capture of a busy scene stays
        // small enough to copy around (~16 KB per run), and cover up to 10 s of play instead of a fraction of a frame.
        const bool timeUp = std::chrono::steady_clock::now() - c.started > std::chrono::seconds(10);
        if (!timeUp && ++c.perProgram[{hash, state.pc}] > 200u)
            return;
        const bool newCode = std::find(c.codeHashes.begin(), c.codeHashes.end(), hash) == c.codeHashes.end();
        if (newCode)
            c.codeHashes.push_back(hash);
        const uint32_t head[4] = {0x314E5552u /* RUN1 */, codeSize, dataSize, newCode ? 1u : 0u};
        std::fwrite(head, sizeof(head), 1, c.file);
        std::fwrite(&hash, 8, 1, c.file);
        std::fwrite(&state, sizeof(state), 1, c.file);
        if (newCode)
            std::fwrite(code, 1, codeSize, c.file);
        std::fwrite(data, 1, dataSize, c.file);
        c.bytes += 24u + sizeof(state) + (newCode ? codeSize : 0u) + dataSize;
        if (timeUp || ++c.runs >= 12000u || c.bytes > 90ull * 1024ull * 1024ull)
        {
            std::fclose(c.file);
            c.file = nullptr;
            g_havenVu1Capture.store(0);
            std::fprintf(stderr, "[haven-vu1cap] captured %u VU1 runs\n", c.runs);
        }
    }
}


// ---------------------------------------------------------------------------------------------
// haven-local: VU1 ahead-of-time translation.
// tools/vu1aot generates haven_vu1_aot.inl: one C++ function per VU instruction pair (pc + the
// 64-bit pair it was generated for) that does exactly what the loop body of havenRunFast() does
// for that pair, with the decode, the hazard lists and the upper op folded into constants. The
// loop below calls the translated function whenever the pair at the current pc matches, and
// falls back to the generic path otherwise, so new or changed microcode still runs.
// PS2X_VU1_AOT=0 turns the translated code off (for comparing).
namespace
{
    struct HavenAotCtx
    {
        VU1Interpreter &vu;
        HavenFastState &st;
        uint8_t *vuData;
        uint32_t dataSize;
        GS &gs;
        PS2Memory *memory;
        uint32_t codeSize;
        uint64_t budgetEnd;
        HavenLsuBranchBackup &lsu;
        bool programEnded;
    };
    using HavenAotFn = int (*)(HavenAotCtx &);
    struct HavenAotProofPair
    {
        uint32_t pc;
        uint64_t raw;
    };
    struct HavenAotEntry
    {
        uint32_t pc;
        uint64_t raw;
        HavenAotFn fn;
        // pairs the flag-liveness proof looked at: the translation is only valid where they match
        const HavenAotProofPair *proof;
        uint32_t proofCount;
    };
}
#if !defined(HAVEN_AOT_GENERATOR) && !defined(HAVEN_RT_ONLY) && __has_include("haven_vu1_aot.inl")
#include "haven_vu1_aot.inl"
#else
static const HavenAotEntry *const kHavenAotEntries = nullptr;
static constexpr uint32_t kHavenAotCount = 0;

#endif
// haven-local: sequential translations (haven_vu1_seq.inl, generated like haven_vu1_aot.inl). For Haven's
// renderers whose results were shown not to depend on pipeline timing (every captured run gives the same GIF
// output, VU memory and registers with all latencies at 1 cycle), each pair runs with no stall/commit
// bookkeeping: its results are visible to the next pair. A renderer is identified by the instruction pair
// at 0x1900 (Haven loads them at 0x1800). PS2X_VU1_SEQ=0 turns them off.
#if !defined(HAVEN_AOT_GENERATOR) && !defined(HAVEN_RT_ONLY) && __has_include("haven_vu1_seq.inl")
#include "haven_vu1_seq.inl"
#else
static const HavenAotEntry *const kHavenSeqEntries = nullptr;
static constexpr uint32_t kHavenSeqCount = 0;
static const uint64_t *const kHavenSeqIds = nullptr;
static constexpr uint32_t kHavenSeqIdCount = 0;
#endif
// haven-local: block translations (haven_vu1_blk.inl, see havenBlkEmit): one function per straight run of
// pairs with the pipeline timing worked out ahead of time. PS2X_VU1_BLK=0 turns them off.
namespace
{
    struct HavenBlkEntry
    {
        HavenAotFn fn;
        const HavenAotProofPair *pairs; // the block's own pairs (the first is its entry pc)
        uint32_t count;
        const HavenAotProofPair *proof; // pairs the flag-liveness proofs of its flag-less FMAC ops looked at
        uint32_t proofCount;
    };
}
// Q/P results that have arrived by now (what the pair-start commit would have done for them).
static inline void havenBlkCommitQP(VU1Interpreter &vu)
{
    if (HV(m_fdiv).valid && HV(m_fdiv).readyCycle <= HV(m_cycle))
    {
        HV(m_state).q = HV(m_fdiv).value;
        const uint32_t currentDi = HV(m_fdiv).statusDi & 0x30u;
        HV(m_state).status = (HV(m_state).status & 0xFCFu) | currentDi | (currentDi << 6);
        HV(m_fdiv) = {};
    }
    for (HavenScalarEntry &entry : HV(m_efu))
        if (entry.valid && entry.readyCycle <= HV(m_cycle))
        {
            HV(m_state).p = entry.value;
            entry = {};
        }
}
// An FMAC flag update that lands after the block ends goes into the flag pipeline as havenFmac() queues it.
static void havenBlkQueueFlag(VU1Interpreter &vu, HavenFastState &st, uint64_t issue, uint64_t ready, uint32_t mac, uint32_t status, uint32_t sticky)
{
    uint32_t index = 0;
    for (HavenFlagEntry &entry : HV(m_flagPipeline))
    {
        if (!entry.valid)
        {
            entry = {};
            entry.valid = true;
            entry.issueCycle = issue;
            entry.readyCycle = ready;
            entry.mac = mac;
            entry.status = status;
            entry.extraSticky = sticky;
            entry.writesMac = true;
            entry.writesStatus = true;
            st.fmacMask |= 1u << index;
            if (ready < st.nextCommit)
                st.nextCommit = ready;
            return;
        }
        ++index;
    }
    HV(reportReservedInstruction)(true, 0xFFFFFFFFu);
}
// Flag updates queued before the block (they are older than any in the block, so they land first).
static void havenBlkCommitFlagsSlow(VU1Interpreter &vu, HavenFastState &st)
{
    uint32_t mask = 0, index = 0;
    for (HavenFlagEntry &entry : HV(m_flagPipeline))
    {
        const uint32_t thisIndex = index++;
        if (!entry.valid)
            continue;
        if (entry.readyCycle > HV(m_cycle)) { mask |= 1u << thisIndex; continue; }
        havenFastCommitFlag(vu, entry);
    }
    st.fmacMask = mask;
    st.pendFlagOther = mask != 0u;
}
static inline void havenBlkCommitFlags(VU1Interpreter &vu, HavenFastState &st)
{
    if (st.pendFlagOther || st.fmacMask != 0u)
        havenBlkCommitFlagsSlow(vu, st);
}
static inline void havenBlkEnd(VU1Interpreter &vu, HavenFastState &st)
{
    st.pendStore = false; // stores landed at once
    bool qp = false;
    if (HV(m_fdiv).valid) { qp = true; if (HV(m_fdiv).readyCycle < st.nextCommit) st.nextCommit = HV(m_fdiv).readyCycle; }
    for (const HavenScalarEntry &e : HV(m_efu))
        if (e.valid) { qp = true; if (e.readyCycle < st.nextCommit) st.nextCommit = e.readyCycle; }
    st.pendQP = qp;
}
#if !defined(HAVEN_AOT_GENERATOR) && !defined(HAVEN_RT_ONLY) && __has_include("haven_vu1_blk.inl")
#include "haven_vu1_blk.inl"
#else
static const HavenBlkEntry *const kHavenBlkEntries = nullptr;
static constexpr uint32_t kHavenBlkCount = 0;
#endif
#include "haven_vu1_rtblk.inl" // haven-local: blocks built at run time for every program
#if !defined(HAVEN_AOT_GENERATOR) && __has_include("haven_vu1_native.inl")
#include "haven_vu1_native.inl" // haven-local: native C++ (SSE) VU1 renderer replacements
#else
static inline uint32_t havenNativeDetect(const uint8_t *, uint32_t) { return 0u; }
static inline bool havenNativeOn() { return false; }
static inline bool havenTryNativeVu1(VU1Interpreter &, HavenFastState &, uint8_t *, uint32_t, GS &, PS2Memory *, uint32_t) { return false; }
#endif
namespace
{
    bool havenAotOn()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_VU1_AOT");
            return kHavenAotCount != 0 && !(v != nullptr && v[0] == '0');
        }();
        return on;
    }
    // Per microcode image: which translated function (if any) runs each pair. A translation is
    // used where its pair matches and, for the ones that skip flag work, every pair its
    // flag-liveness proof looked at matches too. Built once per distinct image.
    struct HavenAotImageTable
    {
        uint64_t hash = 0;
        std::vector<uint8_t> code;
        HavenAotFn fn[kHavenPairs]{};
        bool seqOn = false;
        HavenAotFn seq[kHavenPairs]{};
        HavenAotFn blk[kHavenPairs]{};
        // run-time blocks, built the first time execution reaches a head (see haven_vu1_rtblk.inl)
        bool rtOn = false;
        uint32_t nativeFlags = 0u; // haven-local: native C++ VU1 renderers matching this code image
        mutable bool stickyReads = false;
        mutable std::vector<HavenRtSlot> rt;
        mutable std::map<uint32_t, bool> liveCache;
    };
    bool havenBlkOn()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_VU1_BLK");
            return kHavenBlkCount != 0 && !(v != nullptr && v[0] == '0');
        }();
        return on;
    }
    bool havenSeqOn()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_VU1_SEQ");
            return kHavenSeqCount != 0 && !(v != nullptr && v[0] == '0');
        }();
        return on;
    }
    const HavenAotImageTable *havenAotTable(const uint8_t *code, uint32_t size, PS2Memory *memory = nullptr)
    {
        static std::vector<std::unique_ptr<HavenAotImageTable>> cache;
        static const HavenAotImageTable *last = nullptr;
        // haven-local (speed): VU1 code memory only changes through uploads, which bump the generation;
        // comparing all 16 KB on every run cost ~0.3-0.5 us per run.
        static uint64_t lastGeneration = ~0ull;
        const uint64_t generation = memory ? memory->getVU1CodeGeneration() : ~0ull;
        if (last && memory && generation == lastGeneration)
            return last;
        lastGeneration = generation;
        if (last && last->code.size() == size && std::memcmp(last->code.data(), code, size) == 0)
            return last;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i + 8u <= size; i += 8u) { uint64_t w; std::memcpy(&w, code + i, 8); h = (h ^ w) * 1099511628211ull; }
        for (const auto &t : cache)
            if (t->hash == h && t->code.size() == size && std::memcmp(t->code.data(), code, size) == 0)
                return last = t.get();
        auto t = std::make_unique<HavenAotImageTable>();
        t->hash = h;
        t->code.assign(code, code + size);
        uint32_t used = 0, rejected = 0;
        for (uint32_t k = 0; k < kHavenAotCount; ++k)
        {
            const HavenAotEntry &e = kHavenAotEntries[k];
            if (e.pc + 8u > size) continue;
            uint64_t raw; std::memcpy(&raw, code + e.pc, 8);
            if (raw != e.raw) continue;
            bool ok = true;
            for (uint32_t p = 0; p < e.proofCount && ok; ++p)
            {
                if (e.proof[p].pc + 8u > size) { ok = false; break; }
                uint64_t r; std::memcpy(&r, code + e.proof[p].pc, 8);
                ok = r == e.proof[p].raw;
            }
            if (ok) { t->fn[(e.pc >> 3) & (kHavenPairs - 1u)] = e.fn; ++used; } else ++rejected;
        }
        uint32_t seqUsed = 0;
        uint64_t id = 0;
        if (size >= 0x1908u)
            std::memcpy(&id, code + 0x1900, 8);
        for (uint32_t k = 0; k < kHavenSeqIdCount && havenSeqOn(); ++k)
            if (kHavenSeqIds[k] == id)
                t->seqOn = true;
        if (t->seqOn)
            for (uint32_t k = 0; k < kHavenSeqCount; ++k)
            {
                const HavenAotEntry &e = kHavenSeqEntries[k];
                if (e.pc + 8u > size) continue;
                uint64_t raw; std::memcpy(&raw, code + e.pc, 8);
                if (raw != e.raw) continue;
                bool ok = true;
                for (uint32_t p = 0; p < e.proofCount && ok; ++p)
                {
                    if (e.proof[p].pc + 8u > size) { ok = false; break; }
                    uint64_t r; std::memcpy(&r, code + e.proof[p].pc, 8);
                    ok = r == e.proof[p].raw;
                }
                if (!ok) continue;
                t->seq[(e.pc >> 3) & (kHavenPairs - 1u)] = e.fn;
                ++seqUsed;
            }
        uint32_t blkUsed = 0;
        for (uint32_t k = 0; k < kHavenBlkCount && havenBlkOn(); ++k)
        {
            const HavenBlkEntry &e = kHavenBlkEntries[k];
            bool ok = true;
            for (uint32_t p = 0; p < e.count + e.proofCount && ok; ++p)
            {
                const HavenAotProofPair &r = p < e.count ? e.pairs[p] : e.proof[p - e.count];
                if (r.pc + 8u > size) { ok = false; break; }
                uint64_t raw; std::memcpy(&raw, code + r.pc, 8);
                ok = raw == r.raw;
            }
            HavenAotFn &slot = t->blk[(e.pairs[0].pc >> 3) & (kHavenPairs - 1u)];
            if (ok && !slot) { slot = e.fn; ++blkUsed; }
        }
        t->nativeFlags = havenNativeDetect(code, size);
        t->rtOn = havenRtBlkOn();
        if (t->rtOn)
        {
            t->rt.resize(kHavenPairs);
            t->stickyReads = havenRtStickyReads(code, size);
        }
        // Blocks keep exact pipeline timing; sequential pairs don't (they settle everything at once), and the two
        // must not be mixed in one image. Blocks are at least as fast, so they win where there are any.
        if ((blkUsed != 0u || t->rtOn) && t->seqOn)
        {
            t->seqOn = false;
            std::fill(std::begin(t->seq), std::end(t->seq), nullptr);
            seqUsed = 0;
        }
        if (havenPerfLog())
            std::fprintf(stderr, "[haven-vu1aot] image %016llx: %u translated pairs in use, %u held back by their flag proof, %u sequential, %u blocks%s\n",
                         (unsigned long long)h, used, rejected, seqUsed, blkUsed, t->rtOn ? ", run-time blocks on" : "");
        if (cache.size() >= 256u) cache.erase(cache.begin());
        cache.push_back(std::move(t));
        return last = cache.back().get();
    }
}

#ifdef HAVEN_AOT_GENERATOR
#include <set>
#include <string>
std::set<std::pair<uint32_t, uint64_t>> g_havenAotSeen;
#include <map>
std::map<uint64_t, std::vector<uint8_t>> g_havenAotImages;           // code image by hash
std::map<std::pair<uint32_t, uint64_t>, std::set<uint64_t>> g_havenAotPairImages; // (pc,raw) -> images
static uint64_t g_havenAotCurImage = 0;
static const uint8_t *g_havenAotCurCode = nullptr;
static void havenAotBeginRun(const uint8_t *code, uint32_t size)
{
    {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i + 8u <= size; i += 8u) { uint64_t w; std::memcpy(&w, code + i, 8); h = (h ^ w) * 1099511628211ull; }
        g_havenAotCurImage = h;
        g_havenAotCurCode = code;
        if (!g_havenAotImages.count(h)) g_havenAotImages[h].assign(code, code + size);
    }
}
namespace
{
    uint32_t havenAotPairQueues(VU1Interpreter &vu, uint32_t lower, uint32_t upper, bool ibit);
    // Common lower ops written out inline (same code as VU1Interpreter::execLower); anything else
    // still goes through execLower.
    bool havenAotInlineLower(uint32_t lo, std::string &out)
    {
        char b[512];
        const uint32_t op = (lo >> 25) & 0x7Fu;
        const unsigned dest = (lo >> 21) & 0xFu;
        if (op == 0x00u) // LQ
        {
            std::snprintf(b, sizeof b, "    { uint32_t addr = ((uint32_t)(int32_t)(HV(m_state).vi[%u] + (%d))) * 16u; addr &= (x.dataSize - 1u);\n"
                                       "      if (addr + 16u <= x.dataSize) { float tmp[4]; std::memcpy(tmp, x.vuData + addr, 16); HV(applyDest)(HV(m_state).vf[%u], tmp, %uu); } }\n",
                          VIS(lo), (int)IMM11(lo), FT(lo), dest);
            out = b; return true;
        }
        if (op == 0x08u || op == 0x09u) // IADDIU / ISUBIU
        {
            const int16_t imm = (int16_t)((lo & 0x7FFu) | ((lo >> 10) & 0x7800u));
            if (VIT(lo) == 0u) { out = "    (void)0;\n"; return true; }
            std::snprintf(b, sizeof b, "    HV(m_state).vi[%u] = (int16_t)(HV(m_state).vi[%u] %c (int16_t)(%d));\n", VIT(lo), VIS(lo), op == 0x08u ? '+' : '-', (int)imm);
            out = b; return true;
        }
        if (op != 0x40u) return false;
        const uint32_t funct = lo & 0x3Fu;
        const unsigned vt = VIT(lo), vs = VIS(lo), vd = VID(lo);
        switch (funct)
        {
        case 0x30u: case 0x31u: case 0x34u: case 0x35u:
        {
            if (vd == 0u) { out = "    (void)0;\n"; return true; }
            const char *e = funct == 0x30u ? "(int16_t)(HV(m_state).vi[%u] + HV(m_state).vi[%u])" : funct == 0x31u ? "(int16_t)(HV(m_state).vi[%u] - HV(m_state).vi[%u])"
                          : funct == 0x34u ? "(HV(m_state).vi[%u] & HV(m_state).vi[%u])" : "(HV(m_state).vi[%u] | HV(m_state).vi[%u])";
            char ex[160]; std::snprintf(ex, sizeof ex, e, vs, vt);
            std::snprintf(b, sizeof b, "    HV(m_state).vi[%u] = %s;\n", vd, ex);
            out = b; return true;
        }
        case 0x32u:
        {
            if (vt == 0u) { out = "    (void)0;\n"; return true; }
            const int16_t imm5 = (int16_t)((int32_t)((lo >> 6) & 0x1Fu) << 27 >> 27);
            std::snprintf(b, sizeof b, "    HV(m_state).vi[%u] = (int16_t)(HV(m_state).vi[%u] + (int16_t)(%d));\n", vt, vs, (int)imm5);
            out = b; return true;
        }
        case 0x3Cu: case 0x3Du: case 0x3Eu: case 0x3Fu:
        {
            const uint32_t f2 = (lo & 0x3u) | ((lo >> 4) & 0x7Cu);
            if (f2 == 0x30u)
                std::snprintf(b, sizeof b, "    { float tmp[4]; std::memcpy(tmp, HV(m_state).vf[%u], 16); HV(applyDest)(HV(m_state).vf[%u], tmp, %uu); }\n", FS(lo), FT(lo), dest);
            else if (f2 == 0x31u)
                std::snprintf(b, sizeof b, "    { const float *sv = HV(m_state).vf[%u]; float tmp[4] = {sv[1], sv[2], sv[3], sv[0]}; HV(applyDest)(HV(m_state).vf[%u], tmp, %uu); }\n", FS(lo), FT(lo), dest);
            else if (f2 == 0x34u)
                std::snprintf(b, sizeof b, "    { uint32_t addr = ((uint32_t)(uint16_t)HV(m_state).vi[%u]) * 16u; addr &= (x.dataSize - 1u);\n"
                                           "      if (addr + 16u <= x.dataSize) { float tmp[4]; std::memcpy(tmp, x.vuData + addr, 16); HV(applyDest)(HV(m_state).vf[%u], tmp, %uu); }\n"
                                           "      %s }\n", vs, FT(lo), dest, vs != 0u ? "" : "");
            else
                return false;
            out = b;
            if (f2 == 0x34u && vs != 0u)
            {
                char inc[128]; std::snprintf(inc, sizeof inc, "    HV(m_state).vi[%u] = (int16_t)(HV(m_state).vi[%u] + 1);\n", vs, vs);
                out += inc;
            }
            return true;
        }
        default:
            return false;
        }
    }
    std::string havenAotPairCode(VU1Interpreter &vu, uint32_t pc, uint64_t raw, std::string &name, bool flagsLive)
    {
        static std::vector<uint8_t> code(0x4000);
        static std::unique_ptr<HavenFastState> tmp = std::make_unique<HavenFastState>();
        std::memcpy(code.data() + pc, &raw, 8);
        tmp->pairs[(pc >> 3) & (kHavenPairs - 1u)].valid = false;
        const HavenFastPair &fp = havenFetch(vu, *tmp, code.data(), pc);
        const HavenDecodedPair &d = fp.d;
        char buf[256];
        std::string s;
        auto add = [&](const char *fmt, auto... a) { std::snprintf(buf, sizeof buf, fmt, a...); s += buf; };
        std::snprintf(buf, sizeof buf, "havenAot_%04x_%016llx", pc, (unsigned long long)raw);
        name = buf;
        if (d.upperUsage.reserved || d.lowerUsage.reserved)
            return std::string();
        add("static int %s(HavenAotCtx &x)\n{\n", name.c_str());
        s += "    VU1Interpreter &vu = x.vu;\n    HavenFastState &st = x.st;\n    havenFastCommit(vu, st);\n";
        add("    if (0x%xu + 8u > x.codeSize) return 1;\n", pc);
        // ready
        s += "    const auto ready = [&]() -> uint64_t {\n        uint64_t r = HV(m_cycle);\n";
        for (uint32_t k = 0; k < fp.nReads; ++k)
            add("        r = std::max(r, HV(m_vfReady)[%u][%u]);\n", fp.readReg[k], fp.readComp[k]);
        for (uint32_t m = fp.viRead; m != 0u; m &= m - 1u)
            add("        r = std::max(r, HV(m_viReady)[%u]);\n", (unsigned)__builtin_ctz(m));
        for (uint32_t c = 0; c < 4u; ++c)
            if ((fp.accRead & laneForComponent(c)) != 0u)
                add("        r = std::max(r, HV(m_accReady)[%u]);\n", c);
        const HavenUsage &lu = d.lowerUsage;
        const int pipe = static_cast<int>(lu.pipeline);
        if (pipe == kHavenPipeFdiv || lu.waitQ)
            s += "        if (HV(m_fdiv).valid) r = std::max(r, HV(m_fdiv).readyCycle);\n";
        if (pipe == kHavenPipeEfu)
            s += "        r = std::max(r, HV(m_efuResourceReady));\n";
        if (lu.waitP)
            s += "        for (const HavenScalarEntry &e : HV(m_efu)) if (e.valid) r = std::max(r, e.readyCycle);\n";
        if (pipe == kHavenPipeXgkick)
            s += "        if (HV(m_xgkick).active) r = std::max(r, HV(m_cycle) + 1u);\n";
        s += "        return r; };\n";
        s += "    uint64_t readyCycle = ready();\n"
             "    while (readyCycle > HV(m_cycle))\n    {\n"
             "        if (readyCycle >= x.budgetEnd) { havenFastAdvanceTo(vu, st, x.budgetEnd); break; }\n"
             "        havenFastAdvanceTo(vu, st, readyCycle);\n        readyCycle = ready();\n    }\n"
             "    if (HV(m_cycle) >= x.budgetEnd) return 1;\n";
        add("    uint32_t nextPc = 0x%xu + 8u;\n    if (nextPc >= x.codeSize) nextPc = 0u;\n", pc);
        const char *tail =
            "    HV(m_state).pc = nextPc;\n"
            "    if (HV(m_state).branchPending)\n    {\n"
            "        if (HV(m_state).branchDelay == 0u) { HV(m_state).pc = HV(m_state).branchTarget & HV(microAddressMask)(); HV(m_state).branchPending = false; }\n"
            "        else --HV(m_state).branchDelay;\n    }\n";
        if (fp.trivial)
        {
            s += "    x.lsu.olderValid = HV(m_viBranchBackupValid) && x.lsu.valid;\n"
                 "    x.lsu.olderReg = HV(m_viBranchBackupReg);\n    x.lsu.olderValue = HV(m_viBranchBackupValue);\n"
                 "    x.lsu.valid = false;\n    HV(m_viBranchBackupValid) = false;\n";
            s += tail;
            s += "    bool ended = false;\n"
                 "    if (HV(m_state).haltAfterDelaySlot) { HV(m_state).stoppedByD = HV(m_pendingHaltD); HV(m_state).stoppedByT = HV(m_pendingHaltT); ended = true; }\n"
                 "    else if (HV(m_state).ebit) ended = true;\n"
                 "    ++HV(m_cycle);\n    HV(m_state).cycles = HV(m_cycle);\n    havenFastCommit(vu, st);\n    if (HV(m_xgkick).active) HV(progressXgkick)();\n"
                 "    if (ended) { x.programEnded = true; return 1; }\n    return 0;\n}\n";
            return s;
        }
        const uint8_t writtenVi = fp.writtenVi;
        const HavenVfAccess uw = d.upperUsage.vfWrite, lw = d.lowerUsage.vfWrite;
        const bool hasUpperWrite = uw.reg != 0u;
        const bool hasLowerWrite = lw.reg != 0u && d.suppressedLowerVf != lw.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lw.reg != uw.reg);
        if (writtenVi)
            add("    const int32_t oldVi = HV(m_state).vi[%u];\n", writtenVi);
        if (hasUpperWrite)
            add("    float oldUpperVf[4]; std::memcpy(oldUpperVf, HV(m_state).vf[%u], 16);\n", uw.reg);
        if (hasDistinctLowerWrite)
            add("    float oldLowerVf[4]; std::memcpy(oldLowerVf, HV(m_state).vf[%u], 16);\n", lw.reg);
        if (d.upperUsage.accWrite != 0u)
            s += "    float oldAcc[4]; std::memcpy(oldAcc, HV(m_state).acc, 16);\n";
        if (d.iBit)
        {
            add("    execUpperFast<%s>(vu, st, 0x%08xu);\n", flagsLive ? "true" : "false", d.upper);
            add("    { const uint32_t bits = 0x%08xu; float imm; std::memcpy(&imm, &bits, 4); HV(m_state).i = havenNorm(imm); }\n", d.lower);
        }
        else if (d.upperVfShadowReg != 0u)
        {
            add("    { float oldVf[4], upperVf[4]; std::memcpy(oldVf, HV(m_state).vf[%u], 16);\n", d.upperVfShadowReg);
            add("      execUpperFast<%s>(vu, st, 0x%08xu);\n", flagsLive ? "true" : "false", d.upper);
            add("      std::memcpy(upperVf, HV(m_state).vf[%u], 16); std::memcpy(HV(m_state).vf[%u], oldVf, 16);\n", d.upperVfShadowReg, d.upperVfShadowReg);
            add("      HV(execLower)(0x%08xu, x.vuData, x.dataSize, x.gs, x.memory, 0x%08xu);\n", d.lower, d.upper);
            add("      std::memcpy(HV(m_state).vf[%u], upperVf, 16); }\n", d.upperVfShadowReg);
        }
        else
        {
            add("    execUpperFast<%s>(vu, st, 0x%08xu);\n", flagsLive ? "true" : "false", d.upper);
            std::string inl;
            if (d.lower == 0x8000033Cu || d.lower == 0u)
                ;
            else if (havenAotInlineLower(d.lower, inl))
                s += inl;
            else
                add("    HV(execLower)(0x%08xu, x.vuData, x.dataSize, x.gs, x.memory, 0x%08xu);\n", d.lower, d.upper);
        }
        if (const uint32_t qm = havenAotPairQueues(vu, d.lower, d.upper, d.iBit))
        {
            s += "    if (st.nextCommit > HV(m_cycle) + 1u) st.nextCommit = HV(m_cycle) + 1u;\n";
            if (qm & 1u) s += "    st.pendFlagOther = true;\n";
            if (qm & 2u) s += "    st.pendQP = true;\n";
            if (qm & 4u) s += "    st.pendStore = true;\n";
        }
        s += "    x.lsu.olderValid = HV(m_viBranchBackupValid) && x.lsu.valid;\n"
             "    x.lsu.olderReg = HV(m_viBranchBackupReg);\n    x.lsu.olderValue = HV(m_viBranchBackupValue);\n"
             "    x.lsu.valid = false;\n    HV(m_viBranchBackupValid) = false;\n";
        auto lat = [](const HavenUsage &u, bool vi) { const uint32_t sp = vi ? u.viLatency : u.vfLatency; return sp != 0u ? sp : (uint32_t)u.latency; };
        if (hasUpperWrite)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if ((uw.lanes & laneForComponent(c)) == 0u)
                    add("    HV(m_state).vf[%u][%u] = oldUpperVf[%u];\n", uw.reg, c, c);
            add("    st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + %uu);\n", lat(d.upperUsage, false));
        }
        if (hasDistinctLowerWrite)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if ((lw.lanes & laneForComponent(c)) == 0u)
                    add("    HV(m_state).vf[%u][%u] = oldLowerVf[%u];\n", lw.reg, c, c);
            add("    st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + %uu);\n", lat(d.lowerUsage, false));
        }
        if (d.upperUsage.accWrite != 0u)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if ((d.upperUsage.accWrite & laneForComponent(c)) == 0u)
                    add("    HV(m_state).acc[%u] = oldAcc[%u];\n", c, c);
            add("    st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + %uu);\n", kHavenAccForwardLatency);
        }
        if (writtenVi)
        {
            add("    HV(m_state).vi[%u] = static_cast<int16_t>(HV(m_state).vi[%u]);\n", writtenVi, writtenVi);
            add("    st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + %uu);\n", lat(d.lowerUsage, true));
        }
        for (uint32_t k = 0; k < fp.nMarks; ++k)
            add("    HV(m_vfReady)[%u][%u] = HV(m_cycle) + %uu;\n", fp.markReg[k], fp.markComp[k], fp.markLat[k]);
        for (uint32_t m = fp.viMarkMask; m != 0u; m &= m - 1u)
            add("    HV(m_viReady)[%u] = HV(m_cycle) + %uu;\n", (unsigned)__builtin_ctz(m), fp.viMarkLat);
        for (uint32_t c = 0; c < 4u; ++c)
            if ((fp.accMark & laneForComponent(c)) != 0u)
                add("    HV(m_accReady)[%u] = HV(m_cycle) + %uu;\n", c, kHavenAccForwardLatency);
        if (writtenVi != 0u && d.lowerUsage.delaysNextBranchRead)
        {
            add("    HV(recordViWriteForBranch)(%u, oldVi);\n", writtenVi);
            if (havenIsLsuIncrement(d.lower))
                s += "    x.lsu.valid = true;\n";
        }
        s += "    HV(m_state).vf[0][0] = 0.0f; HV(m_state).vf[0][1] = 0.0f; HV(m_state).vf[0][2] = 0.0f; HV(m_state).vf[0][3] = 1.0f;\n"
             "    HV(m_state).vi[0] = 0;\n";
        s += tail;
        add("    const bool dHalt = %s && HV(m_state).dBitEnabled;\n", d.dBit ? "true" : "false");
        add("    const bool tHalt = %s && HV(m_state).tBitEnabled;\n", d.tBit ? "true" : "false");
        add("    const bool haltBit = dHalt || tHalt;\n    const bool haltBranch = haltBit && %s;\n", pipe == kHavenPipeBranch ? "true" : "false");
        s += "    bool ended = false;\n"
             "    if (HV(m_state).haltAfterDelaySlot) { HV(m_state).stoppedByD = HV(m_pendingHaltD); HV(m_state).stoppedByT = HV(m_pendingHaltT); ended = true; }\n"
             "    else if (HV(m_state).ebit) ended = true;\n"
             "    else if (haltBit && !haltBranch) { HV(m_state).stoppedByD = dHalt; HV(m_state).stoppedByT = tHalt; ended = true; }\n";
        add("    else if (%s) HV(m_state).ebit = true;\n", d.eBit ? "true" : "false");
        s += "    else if (haltBranch) { HV(m_state).haltAfterDelaySlot = true; HV(m_pendingHaltD) = dHalt; HV(m_pendingHaltT) = tHalt; }\n"
             "    ++HV(m_cycle);\n    HV(m_state).cycles = HV(m_cycle);\n    havenFastCommit(vu, st);\n    if (HV(m_xgkick).active) HV(progressXgkick)();\n"
             "    if (ended) { x.programEnded = true; return 1; }\n    return 0;\n}\n";
        return s;
    }
}
namespace
{
    // Does this pair queue anything havenFastCommit() has to pick up (stores, Q, P, clip/flag
    // sets)? FMAC flags queue themselves. Found by running the pair once on a scratch VU.
    uint32_t havenAotPairQueues(VU1Interpreter &vu, uint32_t lower, uint32_t upper, bool ibit)
    {
        static std::unique_ptr<HavenFastState> tmp = std::make_unique<HavenFastState>();
        static std::vector<uint8_t> data(0x4000);
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        for (HavenScalarEntry &e : HV(m_efu)) e = {};
        for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
        HV(m_fdiv) = {};
        HV(m_state).vi[1] = HV(m_state).vi[2] = 0;
        execUpperFast<false>(vu, *tmp, upper);
        const uint32_t sp = (lower & 3u) | ((lower >> 4) & 0x7Cu);
        const uint32_t top = lower >> 25;
        if (!ibit && (top < 0x20u || (top == 0x40u && sp != 0x6Cu)))
        {
            static GS *gs = nullptr;
            HV(execLower)(lower, data.data(), static_cast<uint32_t>(data.size()), *gs, nullptr, upper);
        }
        uint32_t q = HV(m_fdiv).valid ? 2u : 0u;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) if (e.valid) q |= 1u;
        for (HavenScalarEntry &e : HV(m_efu)) if (e.valid) q |= 2u;
        for (HavenStoreEntry &e : HV(m_storePipeline)) if (e.valid) q |= 4u;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        for (HavenScalarEntry &e : HV(m_efu)) e = {};
        for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
        HV(m_fdiv) = {};
        return q;
    }
    bool havenAotUpperWritesFlags(VU1Interpreter &vu, uint32_t upper)
    {
        static std::unique_ptr<HavenFastState> tmp = std::make_unique<HavenFastState>();
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        execUpperFast(vu, *tmp, upper);
        bool w = false;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) if (e.valid && e.writesMac) w = true;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        return w;
    }
    // Can anything observe the MAC/status flags written by the FMAC op at `pc` of this image?
    // Walks every path; a path is safe once another flag-writing pair has issued and 4 more pairs
    // have passed (its flags have landed on top). Reaching a flag read, an indirect jump or the
    // end of the program before that counts as observed.
    bool havenAotFlagsObservable(VU1Interpreter &vu, const std::vector<uint8_t> &img, uint32_t pc, std::set<uint32_t> *visited)
    {
        const uint32_t size = static_cast<uint32_t>(img.size());
        auto lowerAt = [&](uint32_t p) { uint32_t w; std::memcpy(&w, img.data() + p, 4); return w; };
        auto upperAt = [&](uint32_t p) { uint32_t w; std::memcpy(&w, img.data() + p + 4, 4); return w; };
        static std::map<uint32_t, bool> writesCache;
        auto writes = [&](uint32_t up) { auto it = writesCache.find(up); if (it != writesCache.end()) return it->second; return writesCache[up] = havenAotUpperWritesFlags(vu, up); };
        // any sticky-bit status read in the image: be conservative
        for (uint32_t p = 0; p + 8u <= size; p += 8u)
        {
            const uint32_t lo = lowerAt(p), op = lo >> 25;
            const bool ibit = (upperAt(p) & 0x80000000u) != 0u;
            if (!ibit && (op == 0x14u || op == 0x16u || op == 0x17u))
            {
                const uint32_t imm12 = (((lo >> 21) & 1u) << 11) | (lo & 0x7FFu);
                if ((imm12 & 0xFC0u) != 0u) return true;
            }
        }
        std::set<std::pair<uint32_t, int>> seen;
        std::vector<std::tuple<uint32_t, int, int>> work; // pc, pairs since kill (-1 none), pending branch target (-1 none, -2 unknown)
        const uint32_t start = pc + 8u;
        work.push_back({start % size, -1, -1});
        int steps = 0;
        while (!work.empty())
        {
            if (++steps > 200000) return true;
            auto [p, k, pend] = work.back();
            work.pop_back();
            if (k >= 4) continue;
            if (!seen.insert({p * 4096u + (uint32_t)(pend + 2), k}).second) continue;
            if (visited) visited->insert(p);
            const uint32_t lo = lowerAt(p), up = upperAt(p);
            const bool ibit = (up & 0x80000000u) != 0u, ebit = (up & 0x40000000u) != 0u;
            const uint32_t op = lo >> 25;
            if (!ibit && (op == 0x14u || op == 0x16u || op == 0x17u || op == 0x18u || op == 0x1Au || op == 0x1Bu))
                return true; // read before the kill landed
            int nk = k >= 0 ? k + 1 : (writes(up) ? 0 : -1);
            if (nk >= 4) continue;
            // successors
            const uint32_t next = (p + 8u) % size;
            if (pend == -2) return true; // indirect jump target unknown
            if (pend >= 0) { work.push_back({(uint32_t)pend, nk, -1}); continue; }
            if (ebit) { // delay slot then end of program: final state
                (void)0;
                return true;
            }
            if (!ibit && op >= 0x20u && op <= 0x2Fu && op != 0x22u && op != 0x23u && op != 0x26u && op != 0x27u && op != 0x2Au && op != 0x2Bu)
            {
                if (op == 0x24u || op == 0x25u) { work.push_back({next, nk, -2}); continue; }
                int32_t imm = static_cast<int32_t>(lo & 0x7FFu);
                if (imm & 0x400) imm -= 0x800;
                const uint32_t target = static_cast<uint32_t>((static_cast<int32_t>(p) + 8 + imm * 8) & static_cast<int32_t>(size - 1u));
                work.push_back({next, nk, (int)target});
                if (op != 0x20u && op != 0x21u) // conditional: fallthrough after the delay slot too
                    work.push_back({next, nk, (int)((next + 8u) % size)});
                if (op == 0x21u) // BAL: the subroutine returns behind the delay slot
                    work.push_back({next, nk, (int)((next + 8u) % size)});
                continue;
            }
            work.push_back({next, nk, -1});
        }
        return false;
    }
}
void havenAotEmit(const char *path)
{
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    FILE *f = std::fopen(path, "w");
    std::fprintf(f, "// Generated by tools/vu1aot from VU1 captures - do not edit.\n");
    std::vector<std::pair<std::pair<uint32_t, uint64_t>, std::string>> names;
    size_t nLive = 0, nDead = 0;
    std::vector<std::pair<std::string, size_t>> proofs;
    for (const auto &k : g_havenAotSeen)
    {
        std::string name;
        bool live = false;
        std::set<uint32_t> visited;
        const std::vector<uint8_t> *proofImg = nullptr;
        for (uint64_t img : g_havenAotPairImages[k])
        {
            std::set<uint32_t> v;
            if (havenAotFlagsObservable(vu, g_havenAotImages[img], k.first, &v)) { live = true; break; }
            if (!proofImg) { proofImg = &g_havenAotImages[img]; visited = v; }
        }
        if (live) ++nLive; else ++nDead;
        const std::string code = havenAotPairCode(vu, k.first, k.second, name, live);
        if (code.empty())
            continue;
        std::fputs(code.c_str(), f);
        names.push_back({k, name});
        std::string proofName = "nullptr";
        size_t proofCount = 0;
        if (!live && proofImg)
        {
            proofName = name + "_proof";
            std::fprintf(f, "static const HavenAotProofPair %s[] = {", proofName.c_str());
            for (uint32_t p : visited)
            {
                uint64_t r; std::memcpy(&r, proofImg->data() + p, 8);
                std::fprintf(f, "{0x%xu,0x%016llxull},", p, (unsigned long long)r);
                ++proofCount;
            }
            std::fprintf(f, "};\n");
        }
        proofs.push_back({proofName, proofCount});
    }
    std::fprintf(f, "static const HavenAotEntry kHavenAotEntries[] = {\n");
    for (size_t i = 0; i < names.size(); ++i)
        std::fprintf(f, "    {0x%xu, 0x%016llxull, %s, %s, %zuu},\n", names[i].first.first, (unsigned long long)names[i].first.second,
                     names[i].second.c_str(), proofs[i].first.c_str(), proofs[i].second);
    std::fprintf(f, "};\nstatic constexpr uint32_t kHavenAotCount = %zu;\n", names.size());
    std::fprintf(f, "static const uint64_t kHavenAotImageHashes[] = {\n");
    for (const auto &img : g_havenAotImages)
        std::fprintf(f, "    0x%016llxull,\n", (unsigned long long)img.first);
    std::fprintf(f, "};\nstatic constexpr uint32_t kHavenAotImageCount = %zu;\n", g_havenAotImages.size());
    std::fclose(f);
    std::fprintf(stderr, "vu1aot: %zu pairs (flags kept %zu, dropped %zu)\n", names.size(), nLive, nDead);
}

// Sequential translations for the images listed in SEQIMAGES (comma-separated hashes): the AOT pair code
// with the stall loop, pipeline commits and ready marks taken out; whatever the pair queued lands at its end
// (havenSeqSettle). FMAC flags are skipped where the AOT flag-liveness pass shows nobody can read them.
// ---------------------------------------------------------------------------------------------
// haven-local: VU1 block translations (generator side). One C++ function per straight run of pairs
// ("block") with the pipeline timing worked out when generating: every pair's issue cycle is a constant
// offset from the block's entry cycle, so there are no per-pair hazard checks, no per-pair dispatch and no
// pipeline commit scans. Stores land at once (as the store pipeline would, one cycle later, before anything
// else reads memory), FMAC flags land 4 cycles after their pair, Q/P are committed lazily right before a
// pair that can see them. The block runs only when its entry check passes: no branch/halt pending, no flag
// entries or stores in flight, and nothing written before the block (VF/VI/ACC lanes, Q/P units) arrives
// later than the pair that reads it - i.e. no stall comes from outside the block. Otherwise the caller
// runs the pairs one by one as before. Bit-identical to the per-pair engine by construction; checked
// against it on captures (tools/vucap/vu1aot_bench.cpp OUTDIGEST).
namespace
{
    struct HavenBlkAotRef { std::string name; bool live; };
    std::map<std::pair<uint32_t, uint64_t>, HavenBlkAotRef> havenBlkLoadAot(const char *path)
    {
        std::map<std::pair<uint32_t, uint64_t>, HavenBlkAotRef> m;
        FILE *f = path ? std::fopen(path, "r") : nullptr;
        if (!f) { std::fprintf(stderr, "vu1blk: can't read AOT table %s\n", path ? path : "(null)"); return m; }
        char line[512];
        bool inTable = false;
        while (std::fgets(line, sizeof line, f))
        {
            if (std::strstr(line, "kHavenAotEntries[] = {")) { inTable = true; continue; }
            if (!inTable) continue;
            if (line[0] == '}') break;
            unsigned pc; unsigned long long raw; char name[128], proof[160];
            if (std::sscanf(line, " {0x%xu, 0x%llxull, %127[^,], %159[^,],", &pc, &raw, name, proof) == 4)
                m[{pc, (uint64_t)raw}] = {name, std::strcmp(proof, "nullptr") == 0};
        }
        std::fclose(f);
        return m;
    }

    struct HavenBlkScratch { uint32_t fdivLat = 0, efuResLat = 0, efuLat = 0, queues = 0; };
    HavenBlkScratch havenBlkScratch(VU1Interpreter &vu, uint32_t lower, uint32_t upper, bool ibit)
    {
        HavenBlkScratch r;
        static std::vector<uint8_t> data(0x4000);
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        for (HavenScalarEntry &e : HV(m_efu)) e = {};
        for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
        HV(m_fdiv) = {};
        HV(m_cycle) = 1000;
        HV(m_efuResourceReady) = 0;
        HV(m_state).vi[1] = HV(m_state).vi[2] = 0;
        const uint32_t sp = (lower & 3u) | ((lower >> 4) & 0x7Cu);
        const uint32_t top = lower >> 25;
        if (!ibit && (top < 0x20u || (top == 0x40u && sp != 0x6Cu)))
        {
            static GS *gs = nullptr;
            HV(execLower)(lower, data.data(), static_cast<uint32_t>(data.size()), *gs, nullptr, upper);
        }
        if (HV(m_fdiv).valid) { r.queues |= 2u; r.fdivLat = (uint32_t)(HV(m_fdiv).readyCycle - 1000); }
        for (HavenScalarEntry &e : HV(m_efu)) if (e.valid) { r.queues |= 2u; r.efuLat = (uint32_t)(e.readyCycle - 1000); }
        if (HV(m_efuResourceReady) > 1000) r.efuResLat = (uint32_t)(HV(m_efuResourceReady) - 1000);
        for (HavenFlagEntry &e : HV(m_flagPipeline)) if (e.valid) r.queues |= 1u;
        for (HavenStoreEntry &e : HV(m_storePipeline)) if (e.valid) r.queues |= 4u;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        for (HavenScalarEntry &e : HV(m_efu)) e = {};
        for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
        HV(m_fdiv) = {};
        HV(m_cycle) = 0;
        HV(m_efuResourceReady) = 0;
        return r;
    }

    bool havenBlkUpperReadsQ(uint32_t up)
    {
        if ((up & 0x3Cu) == 0x3Cu)
        {
            const uint32_t sp = (up & 3u) | ((up >> 4) & 0x7Cu);
            return sp == 0x1Cu || sp == 0x20u || sp == 0x21u || sp == 0x24u || sp == 0x25u;
        }
        const uint32_t op = up & 0x3Fu;
        return op == 0x1Cu || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u;
    }
    bool havenBlkUpperIsClip(uint32_t up)
    {
        return (up & 0x3Cu) == 0x3Cu && ((up & 3u) | ((up >> 4) & 0x7Cu)) == 0x1Fu;
    }

    // What one pair of a block needs, worked out from its decode.
    struct HavenBlkPair
    {
        uint32_t pc = 0;
        uint64_t raw = 0;
        std::string aotName;
        bool live = false;     // FMAC flags observable
        bool branch = false;
        bool ok = false;       // can be part of a block
        bool readsQ = false, readsP = false, readsFlags = false, fdivPipe = false, efuPipe = false, waitQ = false, waitP = false;
        bool storeInline = false;
        HavenBlkScratch scratch;
    };

    HavenBlkPair havenBlkInspect(VU1Interpreter &vu, uint32_t pc, uint64_t raw, const std::map<std::pair<uint32_t, uint64_t>, HavenBlkAotRef> &aot)
    {
        HavenBlkPair p;
        p.pc = pc; p.raw = raw;
        (void)aot;
        static std::vector<uint8_t> code(0x4000);
        static std::unique_ptr<HavenFastState> tmp = std::make_unique<HavenFastState>();
        std::memcpy(code.data() + pc, &raw, 8);
        tmp->pairs[(pc >> 3) & (kHavenPairs - 1u)].valid = false;
        const HavenFastPair &fp = havenFetch(vu, *tmp, code.data(), pc);
        const HavenDecodedPair &d = fp.d;
        if (d.upperUsage.reserved || d.lowerUsage.reserved) return p;
        if (d.eBit || d.dBit || d.tBit) return p;
        if (havenBlkUpperIsClip(d.upper)) return p;
        const HavenUsage &lu = d.lowerUsage;
        const int pipe = static_cast<int>(lu.pipeline);
        if (pipe == kHavenPipeXgkick) return p;
        if (lu.readsClip || lu.writesClip || d.upperUsage.readsClip || d.upperUsage.writesClip) return p;
        p.scratch = havenBlkScratch(vu, d.lower, d.upper, d.iBit);
        const uint32_t lo = d.lower, top = lo >> 25, f2 = (lo & 3u) | ((lo >> 4) & 0x7Cu);
        if (!d.iBit && (top == 0x01u || (top == 0x40u && (lo & 0x3Cu) == 0x3Cu && (f2 == 0x35u || f2 == 0x37u))))
            p.storeInline = true;
        if ((p.scratch.queues & 1u) != 0u) return p;                        // FSSET/FCSET-like: flag pipeline
        if ((p.scratch.queues & 4u) != 0u && !p.storeInline) return p;     // ISW etc.
        p.branch = !d.iBit && pipe == kHavenPipeBranch;
        p.readsQ = havenBlkUpperReadsQ(d.upper);
        p.fdivPipe = !d.iBit && pipe == kHavenPipeFdiv;
        p.efuPipe = !d.iBit && pipe == kHavenPipeEfu;
        p.waitQ = !d.iBit && lu.waitQ;
        p.waitP = !d.iBit && lu.waitP;
        p.readsP = !d.iBit && top == 0x40u && (lo & 0x3Cu) == 0x3Cu && f2 == 0x64u; // MFP
        p.readsFlags = !d.iBit && top >= 0x10u && top <= 0x1Cu;
        p.ok = true;
        return p;
    }

    // Emits one block function; returns false if the run turned out empty.
    bool havenBlkCode(VU1Interpreter &vu, const std::vector<HavenBlkPair> &ps, uint32_t codeSize, std::string &out, std::string &name)
    {
        if (ps.empty()) return false;
        uint64_t h = 1469598103934665603ull;
        for (const HavenBlkPair &p : ps) { h = (h ^ p.raw) * 1099511628211ull; h = (h ^ (p.live ? 1u : 0u)) * 1099511628211ull; }
        char nb[96];
        std::snprintf(nb, sizeof nb, "havenBlk_%04x_%u_%016llx", ps[0].pc, (unsigned)ps.size(), (unsigned long long)h);
        name = nb;
        std::string s, checks;
        char b[640];
        auto add = [&](std::string &dst, const char *fmt, auto... a) { std::snprintf(b, sizeof b, fmt, a...); dst += b; };
        static std::unique_ptr<HavenFastState> tmp = std::make_unique<HavenFastState>();
        static std::vector<uint8_t> code(0x4000);
        // static schedule
        int64_t vfMark[32][4], viMark[16], accMark[4];
        int vfWriter[32][4], viWriter[16], accWriter[4];
        for (int r = 0; r < 32; ++r) for (int c = 0; c < 4; ++c) { vfMark[r][c] = INT64_MIN; vfWriter[r][c] = -1; }
        for (int r = 0; r < 16; ++r) { viMark[r] = INT64_MIN; viWriter[r] = -1; }
        for (int c = 0; c < 4; ++c) { accMark[c] = INT64_MIN; accWriter[c] = -1; }
        int64_t fdivReady = INT64_MIN, efuRes = INT64_MIN, efuReady = INT64_MIN;
        bool fdivInBlock = false, efuInBlock = false;
        int64_t prevT = -1, writesDoneMax = 0;
        std::vector<int64_t> T(ps.size());
        struct FlagEv { int pair; int64_t land; bool committed; };
        std::vector<FlagEv> flags;
        std::vector<std::string> body(ps.size());
        auto lat = [](const HavenUsage &u, bool vi) { const uint32_t sp = vi ? u.viLatency : u.vfLatency; return (int64_t)(sp != 0u ? sp : (uint32_t)u.latency); };
        for (size_t k = 0; k < ps.size(); ++k)
        {
            const HavenBlkPair &P = ps[k];
            std::memcpy(code.data() + P.pc, &P.raw, 8);
            tmp->pairs[(P.pc >> 3) & (kHavenPairs - 1u)].valid = false;
            const HavenFastPair &fp = havenFetch(vu, *tmp, code.data(), P.pc);
            const HavenDecodedPair &d = fp.d;
            const HavenUsage &lu = d.lowerUsage;
            const int64_t base = prevT + 1;
            int64_t t = base;
            // reads: in-block producers stall statically; others are entry checks
            for (uint32_t i = 0; i < fp.nReads; ++i)
            {
                const uint32_t r = fp.readReg[i], c = fp.readComp[i];
                if (vfWriter[r][c] >= 0) t = std::max(t, vfMark[r][c]);
            }
            for (uint32_t m = fp.viRead; m; m &= m - 1u) { const int r = __builtin_ctz(m); if (viWriter[r] >= 0) t = std::max(t, viMark[r]); }
            for (uint32_t c = 0; c < 4u; ++c) if ((fp.accRead & laneForComponent(c)) && accWriter[c] >= 0) t = std::max(t, accMark[c]);
            if ((P.fdivPipe || P.waitQ) && fdivInBlock) t = std::max(t, fdivReady);
            if (P.efuPipe && efuInBlock) t = std::max(t, efuRes);
            if (P.waitP && efuInBlock) t = std::max(t, efuReady);
            T[k] = t;
            // entry checks for what comes from before the block (read at offset t)
            for (uint32_t i = 0; i < fp.nReads; ++i)
            {
                const uint32_t r = fp.readReg[i], c = fp.readComp[i];
                if (vfWriter[r][c] < 0 && r != 0u) add(checks, "    if (HV(m_vfReady)[%u][%u] > c0 + %lldu) return -1;\n", r, c, (long long)t);
            }
            for (uint32_t m = fp.viRead; m; m &= m - 1u) { const int r = __builtin_ctz(m); if (viWriter[r] < 0) add(checks, "    if (HV(m_viReady)[%d] > c0 + %lldu) return -1;\n", r, (long long)t); }
            for (uint32_t c = 0; c < 4u; ++c) if ((fp.accRead & laneForComponent(c)) && accWriter[c] < 0) add(checks, "    if (HV(m_accReady)[%u] > c0 + %lldu) return -1;\n", c, (long long)t);
            if ((P.fdivPipe || P.waitQ) && !fdivInBlock) add(checks, "    if (HV(m_fdiv).valid && HV(m_fdiv).readyCycle > c0 + %lldu) return -1;\n", (long long)t);
            if (P.efuPipe && !efuInBlock) add(checks, "    if (HV(m_efuResourceReady) > c0 + %lldu) return -1;\n", (long long)t);
            if (P.waitP && !efuInBlock) add(checks, "    for (const HavenScalarEntry &e : HV(m_efu)) if (e.valid && e.readyCycle > c0 + %lldu) return -1;\n", (long long)t);
            std::string &o = body[k];
            add(o, "    // %04x\n", P.pc);
            for (int64_t sc = base; sc < t; ++sc)
                o += "    ++HV(m_cycle); if (HV(m_xgkick).active) HV(progressXgkick)();\n";
            // flags landed by now (older ones queued before the block first)
            bool flagCommitHere = P.readsFlags;
            for (const FlagEv &fe : flags) if (!fe.committed && fe.land <= t) flagCommitHere = true;
            if (flagCommitHere) o += "    havenBlkCommitFlags(vu, st);\n";
            for (FlagEv &fe : flags)
                if (!fe.committed && fe.land <= t)
                {
                    add(o, "    if (fv%d) { HV(m_state).mac = fm%d; HV(m_state).status = (HV(m_state).status & 0xFF0u) | (fs%d & 0xFu) | (((fs%d & 0xFu) | fk%d) << 6); }\n", fe.pair, fe.pair, fe.pair, fe.pair, fe.pair);
                    fe.committed = true;
                }
            if (P.readsQ || P.fdivPipe || P.waitQ || P.readsFlags || P.efuPipe || P.waitP || P.readsP)
                o += "    havenBlkCommitQP(vu);\n";
            const bool needPc = (!d.iBit && d.lower != 0x8000033Cu && d.lower != 0u && !P.storeInline);
            if (needPc) add(o, "    HV(m_state).pc = 0x%xu;\n", P.pc);
            const uint8_t writtenVi = fp.writtenVi;
            const HavenVfAccess uw = d.upperUsage.vfWrite, lw = d.lowerUsage.vfWrite;
            const bool hasUpperWrite = uw.reg != 0u;
            const bool hasLowerWrite = lw.reg != 0u && d.suppressedLowerVf != lw.reg;
            const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lw.reg != uw.reg);
            if (writtenVi) add(o, "    const int32_t oldVi%zu = HV(m_state).vi[%u];\n", k, writtenVi);
            if (hasUpperWrite) add(o, "    float oldU%zu[4]; std::memcpy(oldU%zu, HV(m_state).vf[%u], 16);\n", k, k, uw.reg);
            if (hasDistinctLowerWrite) add(o, "    float oldL%zu[4]; std::memcpy(oldL%zu, HV(m_state).vf[%u], 16);\n", k, k, lw.reg);
            if (d.upperUsage.accWrite != 0u) add(o, "    float oldA%zu[4]; std::memcpy(oldA%zu, HV(m_state).acc, 16);\n", k, k);
            const char *flagT = P.live ? "2" : "0";
            // lower op text
            std::string lowerText;
            {
                const uint32_t lo = d.lower, top = lo >> 25;
                const unsigned dest = (lo >> 21) & 0xFu, fsr = (lo >> 11) & 31u, it = (lo >> 16) & 0xFu;
                char lb[400];
                if (d.iBit || lo == 0x8000033Cu || lo == 0u)
                    ;
                else if (top == 0x01u)
                {
                    const int imm = (int)(int16_t)((lo & 0x400u) ? (lo | 0xF800u) : (lo & 0x7FFu));
                    std::snprintf(lb, sizeof lb, "    havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(int32_t)(HV(m_state).vi[%u] + (%d))) * 16u, HV(m_state).vf[%u], %uu);\n", it, imm, fsr, dest);
                    lowerText = lb;
                }
                else if (P.storeInline)
                {
                    const uint32_t f2 = (lo & 3u) | ((lo >> 4) & 0x7Cu);
                    if (f2 == 0x35u)
                        std::snprintf(lb, sizeof lb, "    havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)HV(m_state).vi[%u]) * 16u, HV(m_state).vf[%u], %uu);%s\n", it, fsr, dest,
                                      it != 0u ? (" HV(m_state).vi[" + std::to_string(it) + "] = (int16_t)(HV(m_state).vi[" + std::to_string(it) + "] + 1);").c_str() : "");
                    else
                        std::snprintf(lb, sizeof lb, "   %s havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)HV(m_state).vi[%u]) * 16u, HV(m_state).vf[%u], %uu);\n",
                                      it != 0u ? (" HV(m_state).vi[" + std::to_string(it) + "] = (int16_t)(HV(m_state).vi[" + std::to_string(it) + "] - 1);").c_str() : "", it, fsr, dest);
                    lowerText = lb;
                }
                else if (!havenAotInlineLower(lo, lowerText))
                {
                    std::snprintf(lb, sizeof lb, "    HV(execLower)(0x%08xu, x.vuData, x.dataSize, x.gs, x.memory, 0x%08xu);\n", lo, d.upper);
                    lowerText = lb;
                }
            }
            if (d.iBit)
            {
                add(o, "    execUpperFast<%s>(vu, st, 0x%08xu);\n", flagT, d.upper);
                add(o, "    { const uint32_t bits = 0x%08xu; float imm; std::memcpy(&imm, &bits, 4); HV(m_state).i = havenNorm(imm); }\n", d.lower);
            }
            else if (d.upperVfShadowReg != 0u)
            {
                add(o, "    { float oldVf[4], upperVf[4]; std::memcpy(oldVf, HV(m_state).vf[%u], 16);\n", d.upperVfShadowReg);
                add(o, "      execUpperFast<%s>(vu, st, 0x%08xu);\n", flagT, d.upper);
                add(o, "      std::memcpy(upperVf, HV(m_state).vf[%u], 16); std::memcpy(HV(m_state).vf[%u], oldVf, 16);\n", d.upperVfShadowReg, d.upperVfShadowReg);
                o += lowerText;
                add(o, "      std::memcpy(HV(m_state).vf[%u], upperVf, 16); }\n", d.upperVfShadowReg);
            }
            else
            {
                add(o, "    execUpperFast<%s>(vu, st, 0x%08xu);\n", flagT, d.upper);
                o += lowerText;
            }
            if (P.live)
            {
                add(o, "    const bool fv%zu = st.seqFlagValid; st.seqFlagValid = false; const uint32_t fm%zu = st.seqMac, fs%zu = st.seqStatus, fk%zu = st.seqSticky;\n", k, k, k, k);
                // whether it wrote flags is only known at run time in principle (dest != 0); fold it into the commit
                flags.push_back({(int)k, t + (int64_t)kHavenFmacLatency, false});
            }
            // VI branch backups (2 deep): only the last pairs before the block's branch / its end matter
            const bool branchBackup = k + 4u >= ps.size();
            if (branchBackup)
                o += "    x.lsu.olderValid = HV(m_viBranchBackupValid) && x.lsu.valid;\n"
                     "    x.lsu.olderReg = HV(m_viBranchBackupReg); x.lsu.olderValue = HV(m_viBranchBackupValue);\n"
                     "    x.lsu.valid = false; HV(m_viBranchBackupValid) = false;\n";
            if (hasUpperWrite)
            {
                for (uint32_t c = 0; c < 4u; ++c)
                    if ((uw.lanes & laneForComponent(c)) == 0u) add(o, "    HV(m_state).vf[%u][%u] = oldU%zu[%u];\n", uw.reg, c, k, c);
                writesDoneMax = std::max(writesDoneMax, t + lat(d.upperUsage, false));
            }
            if (hasDistinctLowerWrite)
            {
                for (uint32_t c = 0; c < 4u; ++c)
                    if ((lw.lanes & laneForComponent(c)) == 0u) add(o, "    HV(m_state).vf[%u][%u] = oldL%zu[%u];\n", lw.reg, c, k, c);
                writesDoneMax = std::max(writesDoneMax, t + lat(d.lowerUsage, false));
            }
            if (d.upperUsage.accWrite != 0u)
            {
                for (uint32_t c = 0; c < 4u; ++c)
                    if ((d.upperUsage.accWrite & laneForComponent(c)) == 0u) add(o, "    HV(m_state).acc[%u] = oldA%zu[%u];\n", c, k, c);
                writesDoneMax = std::max(writesDoneMax, t + (int64_t)kHavenAccForwardLatency);
            }
            if (writtenVi)
            {
                add(o, "    HV(m_state).vi[%u] = static_cast<int16_t>(HV(m_state).vi[%u]);\n", writtenVi, writtenVi);
                writesDoneMax = std::max(writesDoneMax, t + lat(lu, true));
            }
            if (branchBackup && writtenVi != 0u && lu.delaysNextBranchRead)
            {
                add(o, "    HV(recordViWriteForBranch)(%u, oldVi%zu);\n", writtenVi, k);
                if (havenIsLsuIncrement(d.lower)) o += "    x.lsu.valid = true;\n";
            }
            {
                // vf0/vi0 stay constant: put them back only after a pair that could have written them
                const uint32_t up = d.upper, lo = d.lower;
                const uint32_t usp = (up & 3u) | ((up >> 4) & 0x7Cu);
                const bool upperNop = (up & 0x3Cu) == 0x3Cu && (usp == 0x2Fu || usp == 0x30u);
                const bool upperSpecial = (up & 0x3Cu) == 0x3Cu;
                const bool upperWritesFt = upperSpecial && ((usp >= 0x10u && usp <= 0x17u) || usp == 0x1Du); // ITOF/FTOI/ABS
                const bool upperMay = !upperNop && (upperSpecial ? (upperWritesFt && ((up >> 16) & 31u) == 0u) : ((up >> 6) & 31u) == 0u);
                const bool lowerNop = d.iBit || lo == 0x8000033Cu || lo == 0u;
                const bool lowerMay = !lowerNop && (((lo >> 16) & 31u) == 0u ||
                                                    ((lo >> 25) == 0x40u && (lo & 0x3Cu) != 0x3Cu && ((lo >> 6) & 31u) == 0u));
                if (upperMay || lowerMay)
                    o += "    HV(m_state).vf[0][0] = 0.0f; HV(m_state).vf[0][1] = 0.0f; HV(m_state).vf[0][2] = 0.0f; HV(m_state).vf[0][3] = 1.0f; HV(m_state).vi[0] = 0;\n";
            }
            // the last two pairs keep the generic pc/branch bookkeeping (branch + delay slot)
            if (k + 2 >= ps.size())
            {
                uint32_t nextPc = P.pc + 8u; if (nextPc >= codeSize) nextPc = 0u;
                add(o, "    HV(m_state).pc = 0x%xu;\n", nextPc);
                o += "    if (HV(m_state).branchPending)\n    {\n"
                     "        if (HV(m_state).branchDelay == 0u) { HV(m_state).pc = HV(m_state).branchTarget & HV(microAddressMask)(); HV(m_state).branchPending = false; }\n"
                     "        else --HV(m_state).branchDelay;\n    }\n";
            }
            o += "    ++HV(m_cycle); if (HV(m_xgkick).active) HV(progressXgkick)();\n";
            // marks
            for (uint32_t i = 0; i < fp.nMarks; ++i) { vfMark[fp.markReg[i]][fp.markComp[i]] = t + fp.markLat[i]; vfWriter[fp.markReg[i]][fp.markComp[i]] = (int)k; }
            for (uint32_t m = fp.viMarkMask; m; m &= m - 1u) { const int r = __builtin_ctz(m); viMark[r] = t + fp.viMarkLat; viWriter[r] = (int)k; }
            for (uint32_t c = 0; c < 4u; ++c) if (fp.accMark & laneForComponent(c)) { accMark[c] = t + kHavenAccForwardLatency; accWriter[c] = (int)k; }
            if (P.fdivPipe) { fdivInBlock = true; fdivReady = t + P.scratch.fdivLat; }
            if (P.efuPipe) { efuInBlock = true; efuRes = t + P.scratch.efuResLat; efuReady = std::max(efuReady, t + (int64_t)P.scratch.efuLat); }
            prevT = t;
        }
        const int64_t total = prevT + 1;
        add(s, "static int %s(HavenAotCtx &x)\n{\n", name.c_str());
        s += "    VU1Interpreter &vu = x.vu;\n    HavenFastState &st = x.st;\n    havenFastCommit(vu, st);\n"
             "    if (HV(m_state).branchPending || HV(m_state).haltAfterDelaySlot || HV(m_state).ebit) return -1;\n"
             "    if (st.pendStore) return -1;\n"
             "    const uint64_t c0 = HV(m_cycle);\n";
        add(s, "    if (c0 + %lldu > x.budgetEnd) return -1;\n", (long long)total);
        s += checks;
        for (const std::string &o : body) s += o;
        // flags still in flight go to the pipeline (they would have been there)
        s += "    havenBlkCommitFlags(vu, st);\n";
        for (FlagEv &fe : flags)
        {
            if (fe.committed) continue;
            if (fe.land <= total)
            {
                add(s, "    if (fv%d) { HV(m_state).mac = fm%d; HV(m_state).status = (HV(m_state).status & 0xFF0u) | (fs%d & 0xFu) | (((fs%d & 0xFu) | fk%d) << 6); }\n", fe.pair, fe.pair, fe.pair, fe.pair, fe.pair);
                continue;
            }
            add(s, "    if (fv%d) havenBlkQueueFlag(vu, st, c0 + %lldu, c0 + %lldu, fm%d, fs%d, fk%d);\n", fe.pair, (long long)(fe.land - kHavenFmacLatency), (long long)fe.land, fe.pair, fe.pair, fe.pair);
        }
        // ready marks of the last writers, writesDone
        for (int r = 0; r < 32; ++r) for (int c = 0; c < 4; ++c) if (vfWriter[r][c] >= 0) add(s, "    HV(m_vfReady)[%d][%d] = c0 + %lldu;\n", r, c, (long long)vfMark[r][c]);
        for (int r = 0; r < 16; ++r) if (viWriter[r] >= 0) add(s, "    HV(m_viReady)[%d] = c0 + %lldu;\n", r, (long long)viMark[r]);
        for (int c = 0; c < 4; ++c) if (accWriter[c] >= 0) add(s, "    HV(m_accReady)[%d] = c0 + %lldu;\n", c, (long long)accMark[c]);
        add(s, "    st.writesDone = std::max<uint64_t>(st.writesDone, c0 + %lldu);\n", (long long)writesDoneMax);
        add(s, "    HV(m_state).cycles = HV(m_cycle);\n");
        s += "    havenBlkEnd(vu, st);\n";
        if (ps.size() < 2) { uint32_t np = ps.back().pc + 8u; if (np >= codeSize) np = 0u; (void)np; }
        s += "    return 0;\n}\n";
        out = s;
        // pc of a block that does not end in a branch: the generic tail of its last pair already set it
        return true;
    }
}

void havenBlkEmit(const char *path, const char *idList, const char *aotPath)
{
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    const auto aot = havenBlkLoadAot(aotPath);
    std::set<uint64_t> ids;
    bool all = idList && std::strcmp(idList, "all") == 0;
    for (const char *p = idList; p && *p && !all;)
    {
        ids.insert(std::strtoull(p, nullptr, 16));
        p = std::strchr(p, ',');
        if (p) ++p;
    }
    FILE *f = std::fopen(path, "w");
    std::fprintf(f, "// Generated by tools/vu1aot (BLKGEN) from VU1 captures - do not edit.\n");
    std::map<std::string, std::string> funcs;                 // name -> code
    std::map<std::string, std::vector<HavenBlkPair>> funcPairs; // name -> pairs
    std::map<std::pair<uint32_t, uint64_t>, HavenBlkPair> inspected;
    std::set<std::pair<std::string, std::vector<std::pair<uint32_t, uint64_t>>>> entries; // (function, proof)
    size_t nImages = 0;
    const size_t kMaxPairs = 1024;
    for (const auto &img : g_havenAotImages)
    {
        const std::vector<uint8_t> &code = img.second;
        const uint32_t size = static_cast<uint32_t>(code.size());
        uint64_t id = 0;
        if (size >= 0x1908u) std::memcpy(&id, code.data() + 0x1900, 8);
        if (!all && !ids.count(id)) continue;
        ++nImages;
        auto rawAt = [&](uint32_t pc) { uint64_t r; std::memcpy(&r, code.data() + pc, 8); return r; };
        auto seen = [&](uint32_t pc) { return g_havenAotSeen.count({pc, rawAt(pc)}) != 0 && g_havenAotPairImages[{pc, rawAt(pc)}].count(img.first) != 0; };
        auto info = [&](uint32_t pc) -> const HavenBlkPair & {
            const auto key = std::make_pair(pc, rawAt(pc));
            auto it = inspected.find(key);
            if (it == inspected.end()) it = inspected.emplace(key, havenBlkInspect(vu, pc, key.second, aot)).first;
            return it->second;
        };
        // entry points: branch targets, after a branch's delay slot, after a pair that can't be in a block
        std::set<uint32_t> heads;
        for (uint32_t pc = 0; pc + 8u <= size; pc += 8u)
        {
            if (!seen(pc)) continue;
            const HavenBlkPair &p = info(pc);
            const uint32_t prev = pc >= 8u ? pc - 8u : size - 8u, prev2 = pc >= 16u ? pc - 16u : size - 16u + pc;
            const bool prevOk = seen(prev) && info(prev).ok && !info(prev).branch;
            const bool afterDelay = seen(prev2) && info(prev2).branch;
            if (p.ok && (!prevOk || afterDelay)) heads.insert(pc);
            if (p.branch)
            {
                const uint32_t lo = static_cast<uint32_t>(rawAt(pc));
                const uint32_t op = lo >> 25;
                if (op != 0x24u && op != 0x25u)
                {
                    int32_t imm = static_cast<int32_t>(lo & 0x7FFu);
                    if (imm & 0x400) imm -= 0x800;
                    const uint32_t target = static_cast<uint32_t>((static_cast<int32_t>(pc) + 8 + imm * 8) & static_cast<int32_t>(size - 1u));
                    if (seen(target) && info(target).ok) heads.insert(target);
                }
            }
        }
        std::vector<uint32_t> work(heads.begin(), heads.end());
        std::set<uint32_t> done;
        while (!work.empty())
        {
            const uint32_t head = work.back(); work.pop_back();
            if (!done.insert(head).second) continue;
            std::vector<HavenBlkPair> ps;
            uint32_t pc = head;
            while (ps.size() < kMaxPairs && pc + 8u <= size && seen(pc))
            {
                const HavenBlkPair &p = info(pc);
                if (!p.ok) break;
                if (p.branch)
                {
                    const uint32_t ds = pc + 8u;
                    if (ds + 8u > size || !seen(ds) || !info(ds).ok || info(ds).branch) break;
                    ps.push_back(p);
                    ps.push_back(info(ds));
                    pc = ds + 8u;
                    break;
                }
                ps.push_back(p);
                pc += 8u;
            }
            // FMAC flags: kept unless the liveness proof shows nobody can see them in this image
            std::set<uint32_t> proofPcs;
            for (HavenBlkPair &q : ps)
            {
                uint32_t up; std::memcpy(&up, code.data() + q.pc + 4, 4);
                q.live = false;
                if (!havenAotUpperWritesFlags(vu, up)) continue;
                std::set<uint32_t> v;
                if (havenAotFlagsObservable(vu, code, q.pc, &v)) q.live = true;
                else proofPcs.insert(v.begin(), v.end());
            }
            for (const HavenBlkPair &q : ps) proofPcs.erase(q.pc);
            if (ps.size() < 2) continue;
            if (ps.size() == kMaxPairs && !ps.back().branch) work.push_back(pc); // continue where it stopped
            std::string fcode, fname;
            if (!havenBlkCode(vu, ps, size, fcode, fname)) continue;
            funcs.emplace(fname, fcode);
            funcPairs.emplace(fname, ps);
            std::vector<std::pair<uint32_t, uint64_t>> proof;
            for (uint32_t q : proofPcs) proof.push_back({q, rawAt(q)});
            entries.insert({fname, proof});
        }
    }
    for (const auto &fn : funcs)
    {
        std::fputs(fn.second.c_str(), f);
        std::fprintf(f, "static const HavenAotProofPair %s_pairs[] = {", fn.first.c_str());
        for (const HavenBlkPair &p : funcPairs[fn.first])
            std::fprintf(f, "{0x%xu,0x%016llxull},", p.pc, (unsigned long long)p.raw);
        std::fprintf(f, "};\n");
    }
    size_t ne = 0;
    for (const auto &e : entries)
    {
        if (e.second.empty()) { ++ne; continue; }
        std::fprintf(f, "static const HavenAotProofPair %s_proof%zu[] = {", e.first.c_str(), ne++);
        for (const auto &q : e.second)
            std::fprintf(f, "{0x%xu,0x%016llxull},", q.first, (unsigned long long)q.second);
        std::fprintf(f, "};\n");
    }
    std::fprintf(f, "static const HavenBlkEntry kHavenBlkEntries[] = {\n");
    ne = 0;
    for (const auto &e : entries)
    {
        if (e.second.empty())
            std::fprintf(f, "    {%s, %s_pairs, %zuu, nullptr, 0u},\n", e.first.c_str(), e.first.c_str(), funcPairs[e.first].size());
        else
            std::fprintf(f, "    {%s, %s_pairs, %zuu, %s_proof%zu, %zuu},\n", e.first.c_str(), e.first.c_str(), funcPairs[e.first].size(), e.first.c_str(), ne, e.second.size());
        ++ne;
    }
    std::fprintf(f, "};\nstatic constexpr uint32_t kHavenBlkCount = %zu;\n", entries.size());
    std::fclose(f);
    size_t pairs = 0; for (const auto &p : funcPairs) pairs += p.second.size();
    std::fprintf(stderr, "vu1blk: %zu blocks (%zu pairs) from %zu images\n", funcs.size(), pairs, nImages);
}

void havenSeqEmit(const char *path, const char *idList)
{
    VU1Interpreter vu(VU1Interpreter::Unit::VU1);
    std::set<uint64_t> ids, images;
    for (const char *p = idList; p && *p;)
    {
        ids.insert(std::strtoull(p, nullptr, 16));
        p = std::strchr(p, ',');
        if (p) ++p;
    }
    for (const auto &img : g_havenAotImages)
    {
        uint64_t id = 0;
        if (img.second.size() >= 0x1908u) std::memcpy(&id, img.second.data() + 0x1900, 8);
        if (ids.count(id)) images.insert(img.first);
    }
    FILE *f = std::fopen(path, "w");
    std::fprintf(f, "// Generated by tools/vu1aot (SEQIMAGES) from VU1 captures - do not edit.\n");
    std::vector<std::pair<std::pair<uint32_t, uint64_t>, std::string>> names;
    auto cut = [](std::string &t, const std::string &from, const std::string &to) -> bool
    {
        const size_t a = t.find(from);
        if (a == std::string::npos) return false;
        const size_t b = t.find(to, a);
        if (b == std::string::npos) return false;
        t.erase(a, b - a);
        return true;
    };
    auto replaceAll = [](std::string &t, const std::string &from, const std::string &to)
    {
        for (size_t a = 0; (a = t.find(from, a)) != std::string::npos; a += to.size())
            t.replace(a, from.size(), to);
    };
    for (const auto &k : g_havenAotSeen)
    {
        bool inSeq = false;
        for (uint64_t img : g_havenAotPairImages[k])
            if (images.count(img)) inSeq = true;
        if (!inSeq)
            continue;
        std::string name;
        bool live = false;
        std::set<uint32_t> visited;
        const std::vector<uint8_t> *proofImg = nullptr;
        for (uint64_t img : g_havenAotPairImages[k])
        {
            std::set<uint32_t> v;
            if (havenAotFlagsObservable(vu, g_havenAotImages[img], k.first, &v)) { live = true; break; }
            if (!proofImg) { proofImg = &g_havenAotImages[img]; visited = v; }
        }
        std::string code = havenAotPairCode(vu, k.first, k.second, name, live);
        if (code.empty())
            continue;
        const std::string seqName = "havenSeq" + name.substr(std::strlen("havenAot"));
        replaceAll(code, name + "(", seqName + "(");
        // no commit on entry, no stall loop, no budget check per pair
        const std::string entryCommit = "    HavenFastState &st = x.st;\n    havenFastCommit(vu, st);\n";
        if (code.find(entryCommit) != std::string::npos)
            code.replace(code.find(entryCommit), entryCommit.size(), "    HavenFastState &st = x.st;\n");
        if (!cut(code, "    const auto ready = [&]()", "    uint32_t nextPc"))
            cut(code, "    const auto ready = [&]()", "    x.lsu.olderValid");
        // ready marks / writesDone are only for stalls
        std::string out;
        size_t a = 0;
        while (a < code.size())
        {
            size_t e = code.find('\n', a);
            if (e == std::string::npos) e = code.size();
            const std::string line = code.substr(a, e - a + 1);
            if (line.find("HV(m_vfReady)") == std::string::npos && line.find("HV(m_viReady)") == std::string::npos &&
                line.find("HV(m_accReady)") == std::string::npos && line.find("st.writesDone") == std::string::npos)
                out += line;
            a = e + 1;
        }
        code = out;
        replaceAll(code, "    havenFastCommit(vu, st);\n    if (HV(m_xgkick).active) HV(progressXgkick)();\n",
                   "    havenSeqFlags(vu, st);\n    havenSeqSettle(vu, st);\n");
        replaceAll(code, "execUpperFast<true>(", "execUpperFast<2>(");
        // stores land right away
        {
            uint32_t lo; std::memcpy(&lo, &k.second, 4);
            const uint32_t top = lo >> 25, f2 = (lo & 3u) | ((lo >> 4) & 0x7Cu);
            const unsigned dest = (lo >> 21) & 0xFu, fsr = (lo >> 11) & 31u, it = (lo >> 16) & 0xFu;
            char call[160];
            std::snprintf(call, sizeof call, "HV(execLower)(0x%08xu, x.vuData, x.dataSize, x.gs, x.memory, ", lo);
            const size_t at = code.find(call);
            std::string inl;
            char b[400];
            if (top == 0x01u)
            {
                const int imm = (int)(int16_t)((lo & 0x400u) ? (lo | 0xF800u) : (lo & 0x7FFu));
                std::snprintf(b, sizeof b, "havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(int32_t)(HV(m_state).vi[%u] + (%d))) * 16u, HV(m_state).vf[%u], %uu); //", it, imm, fsr, dest);
                inl = b;
            }
            else if (top == 0x40u && (f2 == 0x35u || f2 == 0x37u))
            {
                if (f2 == 0x35u)
                    std::snprintf(b, sizeof b, "{ havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)HV(m_state).vi[%u]) * 16u, HV(m_state).vf[%u], %uu);%s } //", it, fsr, dest,
                                  it != 0u ? (" HV(m_state).vi[" + std::to_string(it) + "] = (int16_t)(HV(m_state).vi[" + std::to_string(it) + "] + 1);").c_str() : "");
                else
                    std::snprintf(b, sizeof b, "{%s havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)HV(m_state).vi[%u]) * 16u, HV(m_state).vf[%u], %uu); } //", 
                                  it != 0u ? (" HV(m_state).vi[" + std::to_string(it) + "] = (int16_t)(HV(m_state).vi[" + std::to_string(it) + "] - 1);").c_str() : "", it, fsr, dest);
                inl = b;
            }
            if (!inl.empty() && at != std::string::npos)
                code.replace(at, 0, inl);
        }
        std::fputs(code.c_str(), f);
        std::string proofName = "nullptr";
        size_t proofCount = 0;
        if (!live && proofImg)
        {
            proofName = seqName + "_proof";
            std::fprintf(f, "static const HavenAotProofPair %s[] = {", proofName.c_str());
            for (uint32_t p : visited)
            {
                uint64_t r; std::memcpy(&r, proofImg->data() + p, 8);
                std::fprintf(f, "{0x%xu,0x%016llxull},", p, (unsigned long long)r);
                ++proofCount;
            }
            std::fprintf(f, "};\n");
        }
        names.push_back({k, seqName + ", " + proofName + ", " + std::to_string(proofCount) + "u"});
    }
    std::fprintf(f, "static const HavenAotEntry kHavenSeqEntries[] = {\n");
    for (const auto &n : names)
        std::fprintf(f, "    {0x%xu, 0x%016llxull, %s},\n", n.first.first, (unsigned long long)n.first.second, n.second.c_str());
    std::fprintf(f, "};\nstatic constexpr uint32_t kHavenSeqCount = %zu;\nstatic const uint64_t kHavenSeqIds[] = {\n", names.size());
    for (uint64_t id : ids)
        std::fprintf(f, "    0x%016llxull,\n", (unsigned long long)id);
    std::fprintf(f, "};\nstatic constexpr uint32_t kHavenSeqIdCount = %zu;\n", ids.size());
    std::fclose(f);
    std::fprintf(stderr, "vu1seq: %zu pairs for %zu renderer ids (%zu captured images)\n", names.size(), ids.size(), images.size());
}
#endif

void havenRunFast(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize,
                  uint8_t *vuData, uint32_t dataSize,
                  GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    if (HV(m_unit) == VU1Interpreter::Unit::VU1)
        havenVu1CaptureRun(HV(m_state), vuCode, codeSize, vuData, dataSize);
    HavenFastState &st = havenFastState(&vu);
    st.nextCommit = 0; // pipelines may have been reset/refilled since the last call: rescan
    st.pendFlagOther = st.pendQP = st.pendStore = true;
    const bool profiling = havenPerfLog() && HV(m_unit) == VU1Interpreter::Unit::VU1;
    const auto profStart = profiling ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint32_t profPc = HV(m_state).pc;
    const uint64_t profCycle = HV(m_cycle);
    uint64_t profId = 0;
    const uint64_t profGifNs = profiling ? havenGifTime().ns.load() : 0u;
    const uint64_t profGifBytes = profiling ? havenGifTime().bytes.load() : 0u;
    if (profiling && codeSize >= 0x1910u)
        std::memcpy(&profId, vuCode + 0x1900, 8);
    // Round toward zero like the VU, in SSE and in x87 (the long double edge cases). Same as fesetround(FE_TOWARDZERO),
    // but the MinGW fegetround/fesetround calls took ~0.25 us per run, at 200k+ runs per second.
    const unsigned int previousCsr = _mm_getcsr();
    unsigned short previousCw = 0;
    __asm__ __volatile__("fnstcw %0" : "=m"(previousCw));
    const unsigned short vuCw = static_cast<unsigned short>(previousCw | 0x0C00u);
    _mm_setcsr(previousCsr | 0x6000u);
    __asm__ __volatile__("fldcw %0" : : "m"(vuCw) : "memory");
    const uint64_t budgetEnd = HV(m_cycle) + maxCycles;
    const uint32_t startPc = HV(m_state).pc;
    const uint64_t startCycle = HV(m_cycle);
    HavenLsuBranchBackup &lsu = g_havenLsuBackup[HV(m_unit) == VU1Interpreter::Unit::VU1 ? 1 : 0];
    bool programEnded = false;
    if (st.writesDone < HV(m_cycle))
        st.writesDone = HV(m_cycle);

#ifdef HAVEN_AOT_GENERATOR
    havenAotBeginRun(vuCode, codeSize);
#endif
    HavenAotCtx aot{vu, st, vuData, dataSize, gs, memory, codeSize, budgetEnd, lsu, false};
    const HavenAotImageTable *aotTable = ((havenNativeOn() || havenAotOn() || havenSeqOn() || havenRtBlkOn()) && HV(m_unit) == VU1Interpreter::Unit::VU1) ? havenAotTable(vuCode, codeSize, memory) : nullptr;
    if (aotTable && aotTable->nativeFlags != 0u &&
        havenTryNativeVu1(vu, st, vuData, dataSize, gs, memory, aotTable->nativeFlags))
    {
        programEnded = true;
    }
    else
    {
    if (aotTable && aotTable->seqOn)
        havenSeqSettle(vu, st);
    const bool aotOn = aotTable && havenAotOn(); // once per run, not per pair
    const bool blkOn = aotOn && havenBlkOn();
    const bool rtOn = aotTable && aotTable->rtOn;
    uint32_t rtExpect = ~0u;   // pc the previous pair-by-pair step led to sequentially
    bool rtForce = false;      // try a block at the next pc (after a pair that can't start one)
    uint32_t rtAfterBranch = 0; // countdown: try a block after a branch's delay slot
    const bool seqOn = aotTable && aotTable->seqOn;
    while (HV(m_cycle) < budgetEnd && !HV(m_stopRequested))
    {
        if (blkOn && HV(m_state).pc + 8u <= codeSize && (HV(m_state).pc & 7u) == 0u)
        {
            if (const HavenAotFn fn = aotTable->blk[(HV(m_state).pc >> 3) & (kHavenPairs - 1u)])
            {
                const int r = fn(aot);
                if (r >= 0)
                {
                    if (aot.programEnded) { programEnded = true; break; }
                    if (r) break;
                    rtExpect = ~0u;
                    continue;
                }
            }
        }
        if (rtOn && HV(m_state).pc + 8u <= codeSize && (HV(m_state).pc & 7u) == 0u)
        {
            const uint32_t pc = HV(m_state).pc;
            bool tryRt = pc != rtExpect || rtForce;
            rtForce = false;
            if (rtAfterBranch != 0u && --rtAfterBranch == 0u)
                tryRt = true;
            if (tryRt)
            {
                HavenRtSlot &slot = aotTable->rt[(pc >> 3) & (kHavenPairs - 1u)];
                if (!slot.built)
                {
                    slot.built = true;
                    slot.block = havenRtBuild(vuCode, codeSize, pc, aotTable->stickyReads, aotTable->liveCache);
                }
                if (slot.block)
                {
                    if (havenRtRun(aot, *slot.block) == 0)
                    {
                        rtExpect = ~0u;
                        continue;
                    }
                }
                else
                    rtForce = true;
            }
            // this pc runs pair by pair
            rtExpect = pc + 8u >= codeSize ? 0u : pc + 8u;
            uint32_t lo, up;
            std::memcpy(&lo, vuCode + pc, 4);
            std::memcpy(&up, vuCode + pc + 4, 4);
            const uint32_t op = lo >> 25;
            if ((up & 0x80000000u) == 0u && ((op >= 0x20u && op <= 0x21u) || (op >= 0x24u && op <= 0x25u) || (op >= 0x28u && op <= 0x29u) || (op >= 0x2Cu && op <= 0x2Fu)))
                rtAfterBranch = 2u;
        }
        if (seqOn && HV(m_state).pc + 8u <= codeSize && (HV(m_state).pc & 7u) == 0u)
        {
            if (const HavenAotFn fn = aotTable->seq[(HV(m_state).pc >> 3) & (kHavenPairs - 1u)])
            {
                const int stop = fn(aot);
                if (aot.programEnded) { programEnded = true; break; }
                if (stop) break;
                continue;
            }
        }
        if (aotOn && HV(m_state).pc + 8u <= codeSize && (HV(m_state).pc & 7u) == 0u)
        {
            if (const HavenAotFn fn = aotTable->fn[(HV(m_state).pc >> 3) & (kHavenPairs - 1u)])
            {
                const int stop = fn(aot);
                if (aot.programEnded) { programEnded = true; break; }
                if (stop) break;
                continue;
            }
        }
        havenFastCommit(vu, st);
        if (HV(m_state).pc + 8u > codeSize)
            break;
        if ((HV(m_state).pc & 7u) != 0u)
            break; // never produced by VU branches; not worth a slow path

        const HavenFastPair &fp = havenFetch(vu, st, vuCode, HV(m_state).pc);
#ifdef HAVEN_AOT_GENERATOR
        g_havenAotSeen.insert({HV(m_state).pc, fp.raw});
        g_havenAotPairImages[{HV(m_state).pc, fp.raw}].insert(g_havenAotCurImage);
#endif
        const HavenDecodedPair &decoded = fp.d;
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
        {
            HV(reportReservedInstruction)(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
            break;
        }

        uint64_t readyCycle = havenFastReady(vu, fp);
        while (readyCycle > HV(m_cycle))
        {
            if (readyCycle >= budgetEnd)
            {
                havenFastAdvanceTo(vu, st, budgetEnd);
                break;
            }
            havenFastAdvanceTo(vu, st, readyCycle);
            readyCycle = havenFastReady(vu, fp);
        }
        if (HV(m_cycle) >= budgetEnd)
            break;

        if (fp.trivial)
        {
            lsu.olderValid = HV(m_viBranchBackupValid) && lsu.valid;
            lsu.olderReg = HV(m_viBranchBackupReg);
            lsu.olderValue = HV(m_viBranchBackupValue);
            lsu.valid = false;
            HV(m_viBranchBackupValid) = false;
            uint32_t nextPc = HV(m_state).pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            HV(m_state).pc = nextPc;
            if (HV(m_state).branchPending)
            {
                if (HV(m_state).branchDelay == 0u)
                {
                    HV(m_state).pc = HV(m_state).branchTarget & HV(microAddressMask)();
                    HV(m_state).branchPending = false;
                }
                else
                    --HV(m_state).branchDelay;
            }
            if (HV(m_state).haltAfterDelaySlot)
            {
                HV(m_state).stoppedByD = HV(m_pendingHaltD);
                HV(m_state).stoppedByT = HV(m_pendingHaltT);
                programEnded = true;
            }
            else if (HV(m_state).ebit)
                programEnded = true;
            ++HV(m_cycle);
            HV(m_state).cycles = HV(m_cycle);
            havenFastCommit(vu, st);
            if (HV(m_xgkick).active) HV(progressXgkick)();
            if (programEnded)
                break;
            continue;
        }

        const uint8_t writtenVi = fp.writtenVi;
        const int32_t oldVi = writtenVi ? HV(m_state).vi[writtenVi] : 0;

        const HavenVfAccess upperWrite = decoded.upperUsage.vfWrite;
        const HavenVfAccess lowerWrite = decoded.lowerUsage.vfWrite;
        const bool hasUpperWrite = upperWrite.reg != 0u;
        const bool hasLowerWrite = lowerWrite.reg != 0u && decoded.suppressedLowerVf != lowerWrite.reg;
        const bool hasDistinctLowerWrite = hasLowerWrite && (!hasUpperWrite || lowerWrite.reg != upperWrite.reg);
        float oldUpperVf[4], oldLowerVf[4], oldAcc[4];
        if (hasUpperWrite)
            std::memcpy(oldUpperVf, HV(m_state).vf[upperWrite.reg], sizeof(oldUpperVf));
        if (hasDistinctLowerWrite)
            std::memcpy(oldLowerVf, HV(m_state).vf[lowerWrite.reg], sizeof(oldLowerVf));
        if (decoded.upperUsage.accWrite != 0u)
            std::memcpy(oldAcc, HV(m_state).acc, sizeof(oldAcc));

        if (decoded.iBit)
        {
            execUpperFast(vu, st, decoded.upper);
            float immediate = 0.0f;
            std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
            HV(m_state).i = havenNorm(immediate);
        }
        else if (decoded.upperVfShadowReg != 0u)
        {
            float oldVf[4], upperVf[4];
            std::memcpy(oldVf, HV(m_state).vf[decoded.upperVfShadowReg], sizeof(oldVf));
            execUpperFast(vu, st, decoded.upper);
            std::memcpy(upperVf, HV(m_state).vf[decoded.upperVfShadowReg], sizeof(upperVf));
            std::memcpy(HV(m_state).vf[decoded.upperVfShadowReg], oldVf, sizeof(oldVf));
            HV(execLower)(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            std::memcpy(HV(m_state).vf[decoded.upperVfShadowReg], upperVf, sizeof(upperVf));
        }
        else
        {
            execUpperFast(vu, st, decoded.upper);
            if (decoded.lower != 0x8000033Cu) // move.(no lanes) vf0, vf0 does nothing
                HV(execLower)(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
        }

        // execLower may have queued Q/P/stores/flags (ready next cycle at the earliest)
        if (st.nextCommit > HV(m_cycle) + 1u)
            st.nextCommit = HV(m_cycle) + 1u;
        st.pendFlagOther = st.pendQP = st.pendStore = true;

        lsu.olderValid = HV(m_viBranchBackupValid) && lsu.valid;
        lsu.olderReg = HV(m_viBranchBackupReg);
        lsu.olderValue = HV(m_viBranchBackupValue);
        lsu.valid = false;
        HV(m_viBranchBackupValid) = false;

        // The reference engine parks each result in a pipeline and commits it `latency` cycles
        // later; every reader stalls until then, so committing now gives the same values. What
        // has to match is which lanes end up written (only the queued lanes, on top of the
        // register as it was before this pair).
        if (hasUpperWrite)
        {
            float *r = HV(m_state).vf[upperWrite.reg];
            for (uint32_t c = 0; c < 4u; ++c)
                if ((upperWrite.lanes & laneForComponent(c)) == 0u)
                    r[c] = oldUpperVf[c];
            const uint32_t lat = decoded.upperUsage.vfLatency != 0u ? decoded.upperUsage.vfLatency : decoded.upperUsage.latency;
            st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + lat);
        }
        if (hasDistinctLowerWrite)
        {
            float *r = HV(m_state).vf[lowerWrite.reg];
            for (uint32_t c = 0; c < 4u; ++c)
                if ((lowerWrite.lanes & laneForComponent(c)) == 0u)
                    r[c] = oldLowerVf[c];
            const uint32_t lat = decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency : decoded.lowerUsage.latency;
            st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + lat);
        }
        if (decoded.upperUsage.accWrite != 0u)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if ((decoded.upperUsage.accWrite & laneForComponent(c)) == 0u)
                    HV(m_state).acc[c] = oldAcc[c];
            st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + kHavenAccForwardLatency);
        }
        if (writtenVi != 0u)
        {
            HV(m_state).vi[writtenVi] = static_cast<int16_t>(HV(m_state).vi[writtenVi]);
            const uint32_t lat = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
            st.writesDone = std::max<uint64_t>(st.writesDone, HV(m_cycle) + lat);
        }

        for (uint32_t k = 0; k < fp.nMarks; ++k)
            HV(m_vfReady)[fp.markReg[k]][fp.markComp[k]] = HV(m_cycle) + fp.markLat[k];
        for (uint32_t m = fp.viMarkMask; m != 0u; m &= m - 1u)
            HV(m_viReady)[static_cast<uint32_t>(__builtin_ctz(m))] = HV(m_cycle) + fp.viMarkLat;
        if (fp.accMark)
            for (uint32_t c = 0; c < 4u; ++c)
                if ((fp.accMark & laneForComponent(c)) != 0u)
                    HV(m_accReady)[c] = HV(m_cycle) + kHavenAccForwardLatency;
        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
        {
            HV(recordViWriteForBranch)(writtenVi, oldVi);
            if (havenIsLsuIncrement(decoded.lower))
                lsu.valid = true;
        }

        HV(m_state).vf[0][0] = 0.0f;
        HV(m_state).vf[0][1] = 0.0f;
        HV(m_state).vf[0][2] = 0.0f;
        HV(m_state).vf[0][3] = 1.0f;
        HV(m_state).vi[0] = 0;

        uint32_t nextPc = HV(m_state).pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        HV(m_state).pc = nextPc;

        if (HV(m_state).branchPending)
        {
            if (HV(m_state).branchDelay == 0u)
            {
                HV(m_state).pc = HV(m_state).branchTarget & HV(microAddressMask)();
                HV(m_state).branchPending = false;
            }
            else
                --HV(m_state).branchDelay;
        }

        const bool dHalt = decoded.dBit && HV(m_state).dBitEnabled;
        const bool tHalt = decoded.tBit && HV(m_state).tBitEnabled;
        const bool haltBit = dHalt || tHalt;
        const bool haltBranch = haltBit && static_cast<int>(decoded.lowerUsage.pipeline) == kHavenPipeBranch;

        if (HV(m_state).haltAfterDelaySlot)
        {
            HV(m_state).stoppedByD = HV(m_pendingHaltD);
            HV(m_state).stoppedByT = HV(m_pendingHaltT);
            programEnded = true;
        }
        else if (HV(m_state).ebit)
            programEnded = true;
        else if (haltBit && !haltBranch)
        {
            HV(m_state).stoppedByD = dHalt;
            HV(m_state).stoppedByT = tHalt;
            programEnded = true;
        }
        else if (decoded.eBit)
            HV(m_state).ebit = true;
        else if (haltBranch)
        {
            HV(m_state).haltAfterDelaySlot = true;
            HV(m_pendingHaltD) = dHalt;
            HV(m_pendingHaltT) = tHalt;
        }

        ++HV(m_cycle);
        HV(m_state).cycles = HV(m_cycle);
        havenFastCommit(vu, st);
        if (HV(m_xgkick).active) HV(progressXgkick)();
        if (programEnded)
            break;
    }
    } // haven-local: end non-native VU1 loop

    if (HV(m_unit) == VU1Interpreter::Unit::VU1 && !programEnded)
    {
        static uint64_t s_exhausted = 0;
        if (++s_exhausted <= 100u)
            std::fprintf(stderr, "[haven-vu1] budget exhausted #%llu (fast engine): start pc=0x%x stopped pc=0x%x after %llu cycles\n",
                         static_cast<unsigned long long>(s_exhausted), startPc, HV(m_state).pc,
                         static_cast<unsigned long long>(HV(m_cycle) - startCycle));
    }
    if (programEnded)
    {
        while (havenFastPending(vu, st))
        {
            ++HV(m_cycle);
            HV(m_state).cycles = HV(m_cycle);
            havenFastCommit(vu, st);
            if (HV(m_xgkick).active) HV(progressXgkick)();
        }
        HV(m_state).ebit = false;
        HV(m_state).haltAfterDelaySlot = false;
        HV(m_pendingHaltD) = false;
        HV(m_pendingHaltT) = false;
    }
    HV(m_state).cycles = HV(m_cycle);
    _mm_setcsr((_mm_getcsr() & ~0x6000u) | (previousCsr & 0x6000u));
    __asm__ __volatile__("fldcw %0" : : "m"(previousCw) : "memory");
    if (profiling)
        havenProfileRun(profPc, profId, HV(m_cycle) - profCycle,
                        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - profStart).count()),
                        havenGifTime().ns.load() - profGifNs, havenGifTime().bytes.load() - profGifBytes);
}

#undef HV
