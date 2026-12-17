// haven-local: VU1 blocks built at run time ("rt blocks"), for every program at every address - no captures.
// Included by haven_vu1_fast.inl after the generated tables.
//
// The first time execution reaches a block head (program start, branch target, the pair after a branch's delay
// slot or after a pair that can't be in a block) of a code image, the straight run of pairs from there to the
// next branch + delay slot is decoded once and its pipeline timing worked out: every pair's issue cycle is a
// constant offset from the block's entry cycle (stalls inside the block are known), FMAC flags land 4 cycles after
// their pair (or are skipped where the flag-liveness walk shows nobody can read them in this image), stores land at
// once, Q/P are committed right before a pair that can see them. Running the block then needs no per-pair hazard
// check, dispatch or pipeline scan. Entry check (the block only runs if it passes, else the pairs run one by one):
// no branch/halt pending, no store in flight, nothing from before the block arrives after the pair that reads it.
// Same semantics as the compiled blocks (havenBlkEmit) - checked bit-for-bit against the per-pair engine and the
// reference engine on F9 captures. PS2X_VU1_RTBLK=0 turns it off.
#include <climits>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <array>
#include <tuple>
#include <utility>
#include <vector>

namespace
{
    bool havenRtBlkOn()
    {
        static const bool on = []
        {
            const char *v = std::getenv("PS2X_VU1_RTBLK");
            return !(v != nullptr && v[0] == '0');
        }();
        return on;
    }

    enum : uint8_t
    {
        kHavenRtCheckVf, kHavenRtCheckVi, kHavenRtCheckAcc, kHavenRtCheckFdiv, kHavenRtCheckEfuRes, kHavenRtCheckEfuWait
    };
    struct HavenRtCheck
    {
        uint8_t kind, reg, comp;
        uint32_t off;
    };
    enum : uint8_t
    {
        kHavenRtLowNop, kHavenRtLowLQ, kHavenRtLowLQI, kHavenRtLowSQ, kHavenRtLowSQI, kHavenRtLowSQD,
        kHavenRtLowIADDIU, kHavenRtLowISUBIU, kHavenRtLowIADD, kHavenRtLowISUB, kHavenRtLowIAND, kHavenRtLowIOR,
        kHavenRtLowIADDI, kHavenRtLowMOVE, kHavenRtLowMR32, kHavenRtLowGeneric
    };
    // Upper ops, one function per opcode: the opcode bits are made constant so execUpperFast's decode folds away
    // and only that op's operand fetch/arith is left (fields fs/ft/fd/dest still come from the instruction).
    using HavenRtUpFn = void (*)(VU1Interpreter &, HavenFastState &, uint32_t);
    template <uint32_t Key, int Flags>
    __attribute__((noinline)) void havenRtUpSpec(VU1Interpreter &vu, HavenFastState &st, uint32_t instr)
    {
        if constexpr (Key < 0x40u)
            execUpperFast<Flags>(vu, st, (instr & ~0x3Fu) | Key);
        else
        {
            constexpr uint32_t sp = Key - 0x40u;
            execUpperFast<Flags>(vu, st, (instr & ~0x7FFu) | (sp & 3u) | ((sp & 0x7Cu) << 4) | 0x3Cu);
        }
    }
    template <int Flags, size_t... I>
    constexpr std::array<HavenRtUpFn, 192> havenRtUpTable(std::index_sequence<I...>)
    {
        return {{&havenRtUpSpec<static_cast<uint32_t>(I), Flags>...}};
    }
    HavenRtUpFn havenRtUpFor(uint32_t instr, bool live)
    {
        static const std::array<HavenRtUpFn, 192> t0 = havenRtUpTable<0>(std::make_index_sequence<192>{});
        static const std::array<HavenRtUpFn, 192> t2 = havenRtUpTable<2>(std::make_index_sequence<192>{});
        const uint32_t key = (instr & 0x3Cu) == 0x3Cu ? 0x40u + ((instr & 3u) | ((instr >> 4) & 0x7Cu)) : (instr & 0x3Fu);
        return live ? t2[key] : t0[key];
    }

    struct HavenRtPair
    {
        HavenRtUpFn up = nullptr;
        uint32_t pc = 0, upper = 0, lower = 0, nextPc = 0;
        uint16_t stall = 0;
        uint16_t flagCommitBegin = 0, flagCommitEnd = 0;
        uint8_t lowKind = kHavenRtLowNop;
        uint8_t writtenVi = 0, uwReg = 0, uwRestore = 0, lwReg = 0, lwRestore = 0, accRestore = 0, shadowReg = 0;
        uint8_t ft = 0, fs = 0, it = 0, is = 0, id = 0, dest = 0;
        int16_t imm = 0;
        bool hasU = false, hasL = false, hasA = false, iBit = false, live = false, needQP = false, needPc = false;
        bool branchBackup = false, recordVi = false, lsuInc = false, resetVf0 = false, tail = false, commitFlags = false;
        bool rare = false;    // needs the full per-pair sequence (else the short one)
        uint16_t trivRun = 0; // this and the next trivRun-1 pairs do nothing but take a cycle
    };
    struct HavenRtMark
    {
        uint8_t kind, reg, comp; // kind: 0 vf, 1 vi, 2 acc
        uint32_t off;
    };
    struct HavenRtFlagEnd
    {
        uint16_t pair;
        uint32_t land;
    };
    struct HavenRtIdxOff
    {
        uint16_t idx; // index into the flattened ready array (vf: reg*4+lane, vi: reg, acc: lane)
        uint32_t off;
    };
    struct HavenRtBlock
    {
        std::vector<HavenRtCheck> checks; // build-time list; the run uses the split/deduplicated ones below
        std::vector<HavenRtIdxOff> vfChecks, viChecks, accChecks, vfMarks, viMarks, accMarks;
        int64_t fdivCheck = -1, efuResCheck = -1, efuWaitCheck = -1; // strictest offset, -1 = none
        // The block's branch goes back to its own head and everything the entry check looks at is either untouched
        // by the block or arrives early enough: a taken loop branch can run the next iteration without the check.
        bool selfLoop = false;
        std::vector<HavenRtPair> pairs;
        std::vector<uint16_t> flagCommits; // pair indices whose flags land before a pair (see flagCommitBegin/End)
        std::vector<HavenRtFlagEnd> endFlags;
        std::vector<HavenRtMark> marks;
        uint32_t total = 0, writesDoneOff = 0;
    };
    struct HavenRtSlot
    {
        bool built = false;
        std::unique_ptr<HavenRtBlock> block; // null: no block can start here
    };

    // ---- build-time helpers (run on a scratch interpreter, never on the live one) ----
    struct HavenRtScratch
    {
        VU1Interpreter vu{VU1Interpreter::Unit::VU1};
        std::unique_ptr<HavenFastState> decodeState = std::make_unique<HavenFastState>();
        std::unique_ptr<HavenFastState> execState = std::make_unique<HavenFastState>();
        std::vector<uint8_t> data = std::vector<uint8_t>(0x4000);
        std::map<uint32_t, bool> upperWritesFlags;
    };
    HavenRtScratch &havenRtScratch()
    {
        static HavenRtScratch *s = new HavenRtScratch();
        return *s;
    }

    bool havenRtUpperWritesFlags(uint32_t upper)
    {
        HavenRtScratch &sc = havenRtScratch();
        auto it = sc.upperWritesFlags.find(upper);
        if (it != sc.upperWritesFlags.end())
            return it->second;
        VU1Interpreter &vu = sc.vu;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        execUpperFast(vu, *sc.execState, upper);
        bool w = false;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) if (e.valid && e.writesMac) w = true;
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        sc.execState->fmacMask = 0;
        sc.upperWritesFlags[upper] = w;
        return w;
    }

    // Same walk as the generator's havenAotFlagsObservable(): can anything read the MAC/status flags written by
    // the FMAC op at pc before 4 more pairs pass after another flag-writing pair?
    bool havenRtFlagsObservable(const uint8_t *img, uint32_t size, uint32_t pc, bool stickyReads)
    {
        if (stickyReads)
            return true;
        auto lowerAt = [&](uint32_t p) { uint32_t w; std::memcpy(&w, img + p, 4); return w; };
        auto upperAt = [&](uint32_t p) { uint32_t w; std::memcpy(&w, img + p + 4, 4); return w; };
        std::set<std::pair<uint32_t, int>> seen;
        std::vector<std::tuple<uint32_t, int, int>> work;
        work.push_back({(pc + 8u) % size, -1, -1});
        int steps = 0;
        while (!work.empty())
        {
            if (++steps > 200000) return true;
            auto [p, k, pend] = work.back();
            work.pop_back();
            if (k >= 4) continue;
            if (!seen.insert({p * 4096u + (uint32_t)(pend + 2), k}).second) continue;
            const uint32_t lo = lowerAt(p), up = upperAt(p);
            const bool ibit = (up & 0x80000000u) != 0u, ebit = (up & 0x40000000u) != 0u;
            const uint32_t op = lo >> 25;
            if (!ibit && (op == 0x14u || op == 0x16u || op == 0x17u || op == 0x18u || op == 0x1Au || op == 0x1Bu))
                return true;
            int nk = k >= 0 ? k + 1 : (havenRtUpperWritesFlags(up) ? 0 : -1);
            if (nk >= 4) continue;
            const uint32_t next = (p + 8u) % size;
            if (pend == -2) return true;
            if (pend >= 0) { work.push_back({(uint32_t)pend, nk, -1}); continue; }
            if (ebit) return true;
            if (!ibit && op >= 0x20u && op <= 0x2Fu && op != 0x22u && op != 0x23u && op != 0x26u && op != 0x27u && op != 0x2Au && op != 0x2Bu)
            {
                if (op == 0x24u || op == 0x25u) { work.push_back({next, nk, -2}); continue; }
                int32_t imm = static_cast<int32_t>(lo & 0x7FFu);
                if (imm & 0x400) imm -= 0x800;
                const uint32_t target = static_cast<uint32_t>((static_cast<int32_t>(p) + 8 + imm * 8) & static_cast<int32_t>(size - 1u));
                work.push_back({next, nk, (int)target});
                if (op != 0x20u && op != 0x21u)
                    work.push_back({next, nk, (int)((next + 8u) % size)});
                if (op == 0x21u)
                    work.push_back({next, nk, (int)((next + 8u) % size)});
                continue;
            }
            work.push_back({next, nk, -1});
        }
        return false;
    }
    bool havenRtStickyReads(const uint8_t *img, uint32_t size)
    {
        for (uint32_t p = 0; p + 8u <= size; p += 8u)
        {
            uint32_t lo, up;
            std::memcpy(&lo, img + p, 4);
            std::memcpy(&up, img + p + 4, 4);
            const uint32_t op = lo >> 25;
            const bool ibit = (up & 0x80000000u) != 0u;
            if (!ibit && (op == 0x14u || op == 0x16u || op == 0x17u))
            {
                const uint32_t imm12 = (((lo >> 21) & 1u) << 11) | (lo & 0x7FFu);
                if ((imm12 & 0xFC0u) != 0u) return true;
            }
        }
        return false;
    }

    // Does this upper op write nothing but its decoded destination lanes (VF reg / ACC)? Tried on the scratch
    // interpreter with two register patterns; any other lane that changes means "no" (then the per-pair engine's
    // put-back of the other lanes is kept).
    bool havenRtUpperWritesOnly(uint32_t upper, uint8_t reg, uint8_t lanes, uint8_t accLanes)
    {
        HavenRtScratch &sc = havenRtScratch();
        VU1Interpreter &vu = sc.vu;
        for (int pattern = 0; pattern < 2; ++pattern)
        {
            for (int r = 0; r < 32; ++r)
                for (int c = 0; c < 4; ++c)
                    HV(m_state).vf[r][c] = (r == 0) ? (c == 3 ? 1.0f : 0.0f) : 1.25f + 0.37f * (float)(r * 4 + c) * (pattern ? -1.0f : 1.0f);
            for (int c = 0; c < 4; ++c) HV(m_state).acc[c] = 3.5f + 0.11f * c * (pattern ? -1.0f : 1.0f);
            HV(m_state).q = pattern ? -2.75f : 1.75f;
            HV(m_state).i = pattern ? 5.5f : -0.625f;
            float before[32][4], accBefore[4];
            std::memcpy(before, HV(m_state).vf, sizeof(before));
            std::memcpy(accBefore, HV(m_state).acc, sizeof(accBefore));
            execUpperFast<0>(vu, *sc.execState, upper);
            for (int r = 0; r < 32; ++r)
                for (int c = 0; c < 4; ++c)
                    if (std::memcmp(&before[r][c], &HV(m_state).vf[r][c], 4) != 0 && !(r == reg && reg != 0 && (lanes & laneForComponent(c))))
                        return false;
            for (int c = 0; c < 4; ++c)
                if (std::memcmp(&accBefore[c], &HV(m_state).acc[c], 4) != 0 && !(accLanes & laneForComponent(c)))
                    return false;
        }
        for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
        sc.execState->fmacMask = 0;
        return true;
    }

    struct HavenRtInfo
    {
        bool ok = false, branch = false, readsQ = false, readsP = false, readsFlags = false;
        bool fdivPipe = false, efuPipe = false, waitQ = false, waitP = false, storeInline = false;
        uint32_t fdivLat = 0, efuResLat = 0, efuLat = 0;
    };

    HavenRtInfo havenRtInspect(const uint8_t *img, uint32_t pc)
    {
        HavenRtInfo p;
        HavenRtScratch &sc = havenRtScratch();
        VU1Interpreter &vu = sc.vu;
        sc.decodeState->pairs[(pc >> 3) & (kHavenPairs - 1u)].valid = false;
        const HavenFastPair &fp = havenFetch(vu, *sc.decodeState, img, pc);
        const HavenDecodedPair &d = fp.d;
        if (d.upperUsage.reserved || d.lowerUsage.reserved) return p;
        if (d.eBit || d.dBit || d.tBit) return p;
        if ((d.upper & 0x3Cu) == 0x3Cu && ((d.upper & 3u) | ((d.upper >> 4) & 0x7Cu)) == 0x1Fu) return p; // CLIP
        const HavenUsage &lu = d.lowerUsage;
        const int pipe = static_cast<int>(lu.pipeline);
        if (pipe == kHavenPipeXgkick) return p;
        if (lu.readsClip || lu.writesClip || d.upperUsage.readsClip || d.upperUsage.writesClip) return p;
        // what the lower op queues, found by running it on the scratch interpreter
        uint32_t queues = 0;
        {
            for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
            for (HavenScalarEntry &e : HV(m_efu)) e = {};
            for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
            HV(m_fdiv) = {};
            HV(m_cycle) = 1000;
            HV(m_efuResourceReady) = 0;
            HV(m_state).vi[1] = HV(m_state).vi[2] = 0;
            const uint32_t sp = (d.lower & 3u) | ((d.lower >> 4) & 0x7Cu);
            const uint32_t top = d.lower >> 25;
            if (!d.iBit && (top < 0x20u || (top == 0x40u && sp != 0x6Cu)))
            {
                GS *gs = nullptr;
                HV(execLower)(d.lower, sc.data.data(), static_cast<uint32_t>(sc.data.size()), *gs, nullptr, d.upper);
            }
            if (HV(m_fdiv).valid) { queues |= 2u; p.fdivLat = (uint32_t)(HV(m_fdiv).readyCycle - 1000); }
            for (HavenScalarEntry &e : HV(m_efu)) if (e.valid) { queues |= 2u; p.efuLat = (uint32_t)(e.readyCycle - 1000); }
            if (HV(m_efuResourceReady) > 1000) p.efuResLat = (uint32_t)(HV(m_efuResourceReady) - 1000);
            for (HavenFlagEntry &e : HV(m_flagPipeline)) if (e.valid) queues |= 1u;
            for (HavenStoreEntry &e : HV(m_storePipeline)) if (e.valid) queues |= 4u;
            for (HavenFlagEntry &e : HV(m_flagPipeline)) e = {};
            for (HavenScalarEntry &e : HV(m_efu)) e = {};
            for (HavenStoreEntry &e : HV(m_storePipeline)) e = {};
            HV(m_fdiv) = {};
            HV(m_cycle) = 0;
            HV(m_efuResourceReady) = 0;
        }
        const uint32_t lo = d.lower, top = lo >> 25, f2 = (lo & 3u) | ((lo >> 4) & 0x7Cu);
        if (!d.iBit && (top == 0x01u || (top == 0x40u && (lo & 0x3Cu) == 0x3Cu && (f2 == 0x35u || f2 == 0x37u))))
            p.storeInline = true;
        if ((queues & 1u) != 0u) return p;
        if ((queues & 4u) != 0u && !p.storeInline) return p;
        p.branch = !d.iBit && pipe == kHavenPipeBranch;
        {
            const uint32_t up = d.upper;
            if ((up & 0x3Cu) == 0x3Cu)
            {
                const uint32_t sp = (up & 3u) | ((up >> 4) & 0x7Cu);
                p.readsQ = sp == 0x1Cu || sp == 0x20u || sp == 0x21u || sp == 0x24u || sp == 0x25u;
            }
            else
            {
                const uint32_t op = up & 0x3Fu;
                p.readsQ = op == 0x1Cu || op == 0x20u || op == 0x21u || op == 0x24u || op == 0x25u;
            }
        }
        p.fdivPipe = !d.iBit && pipe == kHavenPipeFdiv;
        p.efuPipe = !d.iBit && pipe == kHavenPipeEfu;
        p.waitQ = !d.iBit && lu.waitQ;
        p.waitP = !d.iBit && lu.waitP;
        p.readsP = !d.iBit && top == 0x40u && (lo & 0x3Cu) == 0x3Cu && f2 == 0x64u;
        p.readsFlags = !d.iBit && top >= 0x10u && top <= 0x1Cu;
        p.ok = true;
        return p;
    }

    // Which inline form the lower op gets (mirrors havenAotInlineLower and the generated store code).
    void havenRtLowerKind(HavenRtPair &P, bool storeInline)
    {
        const uint32_t lo = P.lower;
        P.dest = static_cast<uint8_t>((lo >> 21) & 0xFu);
        P.ft = static_cast<uint8_t>((lo >> 16) & 31u);
        P.fs = static_cast<uint8_t>((lo >> 11) & 31u);
        P.it = static_cast<uint8_t>((lo >> 16) & 0xFu);
        P.is = static_cast<uint8_t>((lo >> 11) & 0xFu);
        P.id = static_cast<uint8_t>((lo >> 6) & 0xFu);
        if (P.iBit || lo == 0x8000033Cu || lo == 0u) { P.lowKind = kHavenRtLowNop; return; }
        const uint32_t top = lo >> 25;
        if (top == 0x01u)
        {
            P.lowKind = kHavenRtLowSQ;
            P.imm = static_cast<int16_t>((lo & 0x400u) ? (lo | 0xF800u) : (lo & 0x7FFu));
            return;
        }
        if (storeInline)
        {
            const uint32_t f2 = (lo & 3u) | ((lo >> 4) & 0x7Cu);
            P.lowKind = f2 == 0x35u ? kHavenRtLowSQI : kHavenRtLowSQD;
            return;
        }
        if (top == 0x00u) // LQ
        {
            P.lowKind = kHavenRtLowLQ;
            P.imm = IMM11(lo);
            return;
        }
        if (top == 0x08u || top == 0x09u) // IADDIU / ISUBIU
        {
            P.lowKind = top == 0x08u ? kHavenRtLowIADDIU : kHavenRtLowISUBIU;
            P.imm = (int16_t)((lo & 0x7FFu) | ((lo >> 10) & 0x7800u));
            return;
        }
        if (top == 0x40u)
        {
            const uint32_t funct = lo & 0x3Fu;
            switch (funct)
            {
            case 0x30u: P.lowKind = kHavenRtLowIADD; return;
            case 0x31u: P.lowKind = kHavenRtLowISUB; return;
            case 0x34u: P.lowKind = kHavenRtLowIAND; return;
            case 0x35u: P.lowKind = kHavenRtLowIOR; return;
            case 0x32u:
                P.lowKind = kHavenRtLowIADDI;
                P.imm = (int16_t)((int32_t)((lo >> 6) & 0x1Fu) << 27 >> 27);
                return;
            case 0x3Cu: case 0x3Du: case 0x3Eu: case 0x3Fu:
            {
                const uint32_t f2 = (lo & 0x3u) | ((lo >> 4) & 0x7Cu);
                if (f2 == 0x30u) { P.lowKind = kHavenRtLowMOVE; return; }
                if (f2 == 0x31u) { P.lowKind = kHavenRtLowMR32; return; }
                if (f2 == 0x34u) { P.lowKind = kHavenRtLowLQI; return; }
                break;
            }
            default:
                break;
            }
        }
        P.lowKind = kHavenRtLowGeneric;
    }

    std::unique_ptr<HavenRtBlock> havenRtBuild(const uint8_t *img, uint32_t size, uint32_t head, bool stickyReads,
                                               std::map<uint32_t, bool> &liveCache)
    {
        constexpr size_t kMaxPairs = 256;
        std::vector<uint32_t> pcs;
        std::vector<HavenRtInfo> infos;
        uint32_t pc = head;
        while (pcs.size() < kMaxPairs && pc + 8u <= size)
        {
            const HavenRtInfo in = havenRtInspect(img, pc);
            if (!in.ok) break;
            if (in.branch)
            {
                const uint32_t ds = pc + 8u;
                if (ds + 8u > size) break;
                const HavenRtInfo dsi = havenRtInspect(img, ds);
                if (!dsi.ok || dsi.branch) break;
                pcs.push_back(pc); infos.push_back(in);
                pcs.push_back(ds); infos.push_back(dsi);
                break;
            }
            pcs.push_back(pc); infos.push_back(in);
            pc += 8u;
        }
        if (pcs.size() < 2)
            return nullptr;

        auto b = std::make_unique<HavenRtBlock>();
        HavenRtScratch &sc = havenRtScratch();
        VU1Interpreter &vu = sc.vu;
        int64_t vfMark[32][4], viMark[16], accMark[4];
        int vfWriter[32][4], viWriter[16], accWriter[4];
        for (int r = 0; r < 32; ++r) for (int c = 0; c < 4; ++c) { vfMark[r][c] = INT64_MIN; vfWriter[r][c] = -1; }
        for (int r = 0; r < 16; ++r) { viMark[r] = INT64_MIN; viWriter[r] = -1; }
        for (int c = 0; c < 4; ++c) { accMark[c] = INT64_MIN; accWriter[c] = -1; }
        int64_t fdivReady = INT64_MIN, efuRes = INT64_MIN, efuReady = INT64_MIN;
        bool fdivInBlock = false, efuInBlock = false;
        int64_t prevT = -1, writesDoneMax = 0;
        struct FlagEv { uint16_t pair; int64_t land; bool committed; };
        std::vector<FlagEv> flags;
        auto lat = [](const HavenUsage &u, bool vi) { const uint32_t sp = vi ? u.viLatency : u.vfLatency; return (int64_t)(sp != 0u ? sp : (uint32_t)u.latency); };
        const size_t n = pcs.size();
        b->pairs.resize(n);
        for (size_t k = 0; k < n; ++k)
        {
            const HavenRtInfo &in = infos[k];
            sc.decodeState->pairs[(pcs[k] >> 3) & (kHavenPairs - 1u)].valid = false;
            const HavenFastPair &fp = havenFetch(vu, *sc.decodeState, img, pcs[k]);
            const HavenDecodedPair &d = fp.d;
            const HavenUsage &lu = d.lowerUsage;
            HavenRtPair &P = b->pairs[k];
            P.pc = pcs[k];
            P.upper = d.upper;
            P.lower = d.lower;
            P.iBit = d.iBit;
            const int64_t base = prevT + 1;
            int64_t t = base;
            for (uint32_t i = 0; i < fp.nReads; ++i)
            {
                const uint32_t r = fp.readReg[i], c = fp.readComp[i];
                if (vfWriter[r][c] >= 0) t = std::max(t, vfMark[r][c]);
            }
            for (uint32_t m = fp.viRead; m; m &= m - 1u) { const int r = __builtin_ctz(m); if (viWriter[r] >= 0) t = std::max(t, viMark[r]); }
            for (uint32_t c = 0; c < 4u; ++c) if ((fp.accRead & laneForComponent(c)) && accWriter[c] >= 0) t = std::max(t, accMark[c]);
            if ((in.fdivPipe || in.waitQ) && fdivInBlock) t = std::max(t, fdivReady);
            if (in.efuPipe && efuInBlock) t = std::max(t, efuRes);
            if (in.waitP && efuInBlock) t = std::max(t, efuReady);
            if (t - base > 0xFFFF)
                return nullptr;
            P.stall = static_cast<uint16_t>(t - base);
            // entry checks: inputs written before the block
            for (uint32_t i = 0; i < fp.nReads; ++i)
            {
                const uint32_t r = fp.readReg[i], c = fp.readComp[i];
                if (vfWriter[r][c] < 0 && r != 0u) b->checks.push_back({kHavenRtCheckVf, (uint8_t)r, (uint8_t)c, (uint32_t)t});
            }
            for (uint32_t m = fp.viRead; m; m &= m - 1u) { const int r = __builtin_ctz(m); if (viWriter[r] < 0) b->checks.push_back({kHavenRtCheckVi, (uint8_t)r, 0, (uint32_t)t}); }
            for (uint32_t c = 0; c < 4u; ++c) if ((fp.accRead & laneForComponent(c)) && accWriter[c] < 0) b->checks.push_back({kHavenRtCheckAcc, 0, (uint8_t)c, (uint32_t)t});
            if ((in.fdivPipe || in.waitQ) && !fdivInBlock) b->checks.push_back({kHavenRtCheckFdiv, 0, 0, (uint32_t)t});
            if (in.efuPipe && !efuInBlock) b->checks.push_back({kHavenRtCheckEfuRes, 0, 0, (uint32_t)t});
            if (in.waitP && !efuInBlock) b->checks.push_back({kHavenRtCheckEfuWait, 0, 0, (uint32_t)t});
            // flag updates that have landed by this pair
            bool flagCommitHere = in.readsFlags;
            for (const FlagEv &fe : flags) if (!fe.committed && fe.land <= t) flagCommitHere = true;
            P.commitFlags = flagCommitHere;
            P.flagCommitBegin = static_cast<uint16_t>(b->flagCommits.size());
            for (FlagEv &fe : flags)
                if (!fe.committed && fe.land <= t)
                {
                    b->flagCommits.push_back(fe.pair);
                    fe.committed = true;
                }
            P.flagCommitEnd = static_cast<uint16_t>(b->flagCommits.size());
            P.needQP = in.readsQ || in.fdivPipe || in.waitQ || in.readsFlags || in.efuPipe || in.waitP || in.readsP;
            P.needPc = !d.iBit && d.lower != 0x8000033Cu && d.lower != 0u && !in.storeInline;
            P.writtenVi = fp.writtenVi;
            const HavenVfAccess uw = d.upperUsage.vfWrite, lw = d.lowerUsage.vfWrite;
            P.hasU = uw.reg != 0u;
            const bool hasLowerWrite = lw.reg != 0u && d.suppressedLowerVf != lw.reg;
            P.hasL = hasLowerWrite && (!P.hasU || lw.reg != uw.reg);
            P.hasA = d.upperUsage.accWrite != 0u;
            P.uwReg = uw.reg;
            P.lwReg = lw.reg;
            for (uint32_t c = 0; c < 4u; ++c)
            {
                if ((uw.lanes & laneForComponent(c)) == 0u) P.uwRestore |= 1u << c;
                if ((lw.lanes & laneForComponent(c)) == 0u) P.lwRestore |= 1u << c;
                if ((d.upperUsage.accWrite & laneForComponent(c)) == 0u) P.accRestore |= 1u << c;
            }
            P.shadowReg = d.upperVfShadowReg;
            havenRtLowerKind(P, in.storeInline);
            // The put-back of the lanes a write doesn't cover only matters if something else can have changed them in
            // this pair: drop it where the upper op provably writes only its own lanes and the lower op can't touch them.
            const bool upperOnly = P.shadowReg == 0u && !P.iBit && havenRtUpperWritesOnly(d.upper, uw.reg, uw.lanes, d.upperUsage.accWrite);
            if (upperOnly)
            {
                const bool lowerSameReg = lw.reg != 0u && lw.reg == uw.reg;
                if (!lowerSameReg && P.lowKind != kHavenRtLowGeneric) P.uwRestore = 0;
                P.accRestore = 0; // lower ops never write ACC
            }
            if (upperOnly && P.hasL && lw.lanes == P.dest && (P.lowKind == kHavenRtLowLQ || P.lowKind == kHavenRtLowLQI ||
                                                             P.lowKind == kHavenRtLowMOVE || P.lowKind == kHavenRtLowMR32))
                P.lwRestore = 0; // these write exactly their dest lanes of ft, and the upper op wrote only another reg
            // FMAC flags: kept unless nobody can see them in this image
            uint32_t rawUpper;
            std::memcpy(&rawUpper, img + P.pc + 4, 4);
            if (havenRtUpperWritesFlags(rawUpper))
            {
                auto it = liveCache.find(P.pc);
                if (it == liveCache.end())
                    it = liveCache.emplace(P.pc, havenRtFlagsObservable(img, size, P.pc, stickyReads)).first;
                P.live = it->second;
            }
            P.up = havenRtUpFor(P.upper, P.live);
            if (P.live)
                flags.push_back({static_cast<uint16_t>(k), t + (int64_t)kHavenFmacLatency, false});
            P.branchBackup = k + 4u >= n;
            if (P.hasU) writesDoneMax = std::max(writesDoneMax, t + lat(d.upperUsage, false));
            if (P.hasL) writesDoneMax = std::max(writesDoneMax, t + lat(d.lowerUsage, false));
            if (P.hasA) writesDoneMax = std::max(writesDoneMax, t + (int64_t)kHavenAccForwardLatency);
            if (P.writtenVi) writesDoneMax = std::max(writesDoneMax, t + lat(lu, true));
            P.recordVi = P.branchBackup && P.writtenVi != 0u && lu.delaysNextBranchRead;
            P.lsuInc = P.recordVi && havenIsLsuIncrement(d.lower);
            {
                const uint32_t up = d.upper, lo = d.lower;
                const uint32_t usp = (up & 3u) | ((up >> 4) & 0x7Cu);
                const bool upperNop = (up & 0x3Cu) == 0x3Cu && (usp == 0x2Fu || usp == 0x30u);
                const bool upperSpecial = (up & 0x3Cu) == 0x3Cu;
                const bool upperWritesFt = upperSpecial && ((usp >= 0x10u && usp <= 0x17u) || usp == 0x1Du);
                const bool upperMay = !upperNop && (upperSpecial ? (upperWritesFt && ((up >> 16) & 31u) == 0u) : ((up >> 6) & 31u) == 0u);
                const bool lowerNop = d.iBit || lo == 0x8000033Cu || lo == 0u;
                const bool lowerMay = !lowerNop && (((lo >> 16) & 31u) == 0u ||
                                                    ((lo >> 25) == 0x40u && (lo & 0x3Cu) != 0x3Cu && ((lo >> 6) & 31u) == 0u));
                P.resetVf0 = upperMay || lowerMay;
            }
            P.tail = k + 2u >= n;
            P.nextPc = P.pc + 8u >= size ? 0u : P.pc + 8u;
            for (uint32_t i = 0; i < fp.nMarks; ++i) { vfMark[fp.markReg[i]][fp.markComp[i]] = t + fp.markLat[i]; vfWriter[fp.markReg[i]][fp.markComp[i]] = (int)k; }
            for (uint32_t m = fp.viMarkMask; m; m &= m - 1u) { const int r = __builtin_ctz(m); viMark[r] = t + fp.viMarkLat; viWriter[r] = (int)k; }
            for (uint32_t c = 0; c < 4u; ++c) if (fp.accMark & laneForComponent(c)) { accMark[c] = t + kHavenAccForwardLatency; accWriter[c] = (int)k; }
            if (in.fdivPipe) { fdivInBlock = true; fdivReady = t + in.fdivLat; }
            if (in.efuPipe) { efuInBlock = true; efuRes = t + in.efuResLat; efuReady = std::max(efuReady, t + (int64_t)in.efuLat); }
            prevT = t;
        }
        b->total = static_cast<uint32_t>(prevT + 1);
        {
            std::vector<bool> trivial(n);
            for (size_t k = 0; k < n; ++k)
            {
                HavenRtPair &P = b->pairs[k];
                sc.decodeState->pairs[(P.pc >> 3) & (kHavenPairs - 1u)].valid = false;
                const HavenFastPair &fp = havenFetch(vu, *sc.decodeState, img, P.pc);
                P.rare = P.stall != 0u || P.commitFlags || P.shadowReg != 0u || P.iBit || P.live || P.recordVi || P.tail;
                trivial[k] = fp.trivial && !P.rare && !P.needQP && !P.needPc && !P.branchBackup && !P.resetVf0 && P.writtenVi == 0u &&
                             !P.hasU && !P.hasL && !P.hasA && P.lowKind == kHavenRtLowNop;
            }
            for (size_t k = n; k-- > 0;)
                if (trivial[k])
                    b->pairs[k].trivRun = static_cast<uint16_t>(k + 1 < n && b->pairs[k + 1].trivRun != 0u ? b->pairs[k + 1].trivRun + 1u : 1u);
        }
        for (const FlagEv &fe : flags)
            if (!fe.committed)
                b->endFlags.push_back({fe.pair, static_cast<uint32_t>(fe.land)});
        for (int r = 0; r < 32; ++r) for (int c = 0; c < 4; ++c) if (vfWriter[r][c] >= 0) b->marks.push_back({0, (uint8_t)r, (uint8_t)c, (uint32_t)vfMark[r][c]});
        for (int r = 0; r < 16; ++r) if (viWriter[r] >= 0) b->marks.push_back({1, (uint8_t)r, 0, (uint32_t)viMark[r]});
        for (int c = 0; c < 4; ++c) if (accWriter[c] >= 0) b->marks.push_back({2, 0, (uint8_t)c, (uint32_t)accMark[c]});
        b->writesDoneOff = static_cast<uint32_t>(writesDoneMax);
        // self loop?
        {
            const HavenRtPair &last2 = b->pairs[n >= 2 ? n - 2 : 0];
            const uint32_t lo = last2.lower, op = lo >> 25;
            bool loops = false;
            if (!last2.iBit && infos[n >= 2 ? n - 2 : 0].branch && op != 0x24u && op != 0x25u)
            {
                int32_t imm = static_cast<int32_t>(lo & 0x7FFu);
                if (imm & 0x400) imm -= 0x800;
                const uint32_t target = static_cast<uint32_t>((static_cast<int32_t>(last2.pc) + 8 + imm * 8) & static_cast<int32_t>(size - 1u));
                loops = target == head && infos[n - 1].ok && !infos[n - 1].branch;
            }
            const int64_t total = static_cast<int64_t>(b->total);
            bool safe = loops;
            for (const HavenRtCheck &c : b->checks)
            {
                if (!safe) break;
                int64_t mark = INT64_MIN;
                if (c.kind == kHavenRtCheckVf && vfWriter[c.reg][c.comp] >= 0) mark = vfMark[c.reg][c.comp];
                else if (c.kind == kHavenRtCheckVi && viWriter[c.reg] >= 0) mark = viMark[c.reg];
                else if (c.kind == kHavenRtCheckAcc && accWriter[c.comp] >= 0) mark = accMark[c.comp];
                else if (c.kind == kHavenRtCheckFdiv && fdivInBlock) mark = fdivReady;
                else if (c.kind == kHavenRtCheckEfuRes && efuInBlock) mark = efuRes;
                else if (c.kind == kHavenRtCheckEfuWait && efuInBlock) mark = efuReady;
                if (mark != INT64_MIN && mark - total > (int64_t)c.off) safe = false;
            }
            b->selfLoop = safe;
        }
        // the run only needs the strictest (earliest) offset per input
        {
            std::map<uint32_t, uint32_t> vf, vi, acc;
            for (const HavenRtCheck &c : b->checks)
            {
                auto keep = [&](std::map<uint32_t, uint32_t> &m, uint32_t idx) { auto it = m.find(idx); if (it == m.end() || c.off < it->second) m[idx] = c.off; };
                auto keepOne = [&](int64_t &v) { if (v < 0 || (int64_t)c.off < v) v = c.off; };
                switch (c.kind)
                {
                case kHavenRtCheckVf: keep(vf, c.reg * 4u + c.comp); break;
                case kHavenRtCheckVi: keep(vi, c.reg); break;
                case kHavenRtCheckAcc: keep(acc, c.comp); break;
                case kHavenRtCheckFdiv: keepOne(b->fdivCheck); break;
                case kHavenRtCheckEfuRes: keepOne(b->efuResCheck); break;
                default: keepOne(b->efuWaitCheck); break;
                }
            }
            for (const auto &e : vf) b->vfChecks.push_back({(uint16_t)e.first, e.second});
            for (const auto &e : vi) b->viChecks.push_back({(uint16_t)e.first, e.second});
            for (const auto &e : acc) b->accChecks.push_back({(uint16_t)e.first, e.second});
            for (const HavenRtMark &m : b->marks)
            {
                if (m.kind == 0) b->vfMarks.push_back({(uint16_t)(m.reg * 4u + m.comp), m.off});
                else if (m.kind == 1) b->viMarks.push_back({(uint16_t)m.reg, m.off});
                else b->accMarks.push_back({(uint16_t)m.comp, m.off});
            }
        }
        return b;
    }


    __attribute__((always_inline)) inline void havenRtLower(HavenAotCtx &x, const HavenRtPair &P)
    {
        VU1Interpreter &vu = x.vu;
        auto &s = HV(m_state);
        switch (P.lowKind)
        {
        case kHavenRtLowNop:
            return;
        case kHavenRtLowLQ:
        {
            uint32_t addr = ((uint32_t)(int32_t)(s.vi[P.is] + P.imm)) * 16u;
            addr &= (x.dataSize - 1u);
            if (addr + 16u <= x.dataSize) { float tmp[4]; std::memcpy(tmp, x.vuData + addr, 16); HV(applyDest)(s.vf[P.ft], tmp, P.dest); }
            return;
        }
        case kHavenRtLowLQI:
        {
            uint32_t addr = ((uint32_t)(uint16_t)s.vi[P.is]) * 16u;
            addr &= (x.dataSize - 1u);
            if (addr + 16u <= x.dataSize) { float tmp[4]; std::memcpy(tmp, x.vuData + addr, 16); HV(applyDest)(s.vf[P.ft], tmp, P.dest); }
            if (P.is != 0u)
                s.vi[P.is] = (int16_t)(s.vi[P.is] + 1);
            return;
        }
        case kHavenRtLowSQ:
            havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(int32_t)(s.vi[P.it] + P.imm)) * 16u, s.vf[P.fs], P.dest);
            return;
        case kHavenRtLowSQI:
            havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)s.vi[P.it]) * 16u, s.vf[P.fs], P.dest);
            if (P.it != 0u)
                s.vi[P.it] = (int16_t)(s.vi[P.it] + 1);
            return;
        case kHavenRtLowSQD:
            if (P.it != 0u)
                s.vi[P.it] = (int16_t)(s.vi[P.it] - 1);
            havenSeqStore(vu, x.vuData, x.dataSize, ((uint32_t)(uint16_t)s.vi[P.it]) * 16u, s.vf[P.fs], P.dest);
            return;
        case kHavenRtLowIADDIU:
            if (P.it != 0u) s.vi[P.it] = (int16_t)(s.vi[P.is] + (int16_t)P.imm);
            return;
        case kHavenRtLowISUBIU:
            if (P.it != 0u) s.vi[P.it] = (int16_t)(s.vi[P.is] - (int16_t)P.imm);
            return;
        case kHavenRtLowIADD:
            if (P.id != 0u) s.vi[P.id] = (int16_t)(s.vi[P.is] + s.vi[P.it]);
            return;
        case kHavenRtLowISUB:
            if (P.id != 0u) s.vi[P.id] = (int16_t)(s.vi[P.is] - s.vi[P.it]);
            return;
        case kHavenRtLowIAND:
            if (P.id != 0u) s.vi[P.id] = (s.vi[P.is] & s.vi[P.it]);
            return;
        case kHavenRtLowIOR:
            if (P.id != 0u) s.vi[P.id] = (s.vi[P.is] | s.vi[P.it]);
            return;
        case kHavenRtLowIADDI:
            if (P.it != 0u) s.vi[P.it] = (int16_t)(s.vi[P.is] + (int16_t)P.imm);
            return;
        case kHavenRtLowMOVE:
        {
            float tmp[4];
            std::memcpy(tmp, s.vf[P.fs], 16);
            HV(applyDest)(s.vf[P.ft], tmp, P.dest);
            return;
        }
        case kHavenRtLowMR32:
        {
            const float *sv = s.vf[P.fs];
            float tmp[4] = {sv[1], sv[2], sv[3], sv[0]};
            HV(applyDest)(s.vf[P.ft], tmp, P.dest);
            return;
        }
        default:
            HV(execLower)(P.lower, x.vuData, x.dataSize, x.gs, x.memory, P.upper);
            return;
        }
    }

    // Runs one rt block. -1: entry check failed (nothing done), 0: ran.
    int havenRtRun(HavenAotCtx &x, const HavenRtBlock &b)
    {
        VU1Interpreter &vu = x.vu;
        HavenFastState &st = x.st;
        havenFastCommit(vu, st);
        if (HV(m_state).branchPending || HV(m_state).haltAfterDelaySlot || HV(m_state).ebit) return -1;
        if (st.pendStore) return -1;
        const uint64_t c0 = HV(m_cycle);
        if (c0 + b.total > x.budgetEnd) return -1;
        {
            const uint64_t *vfReady = &HV(m_vfReady)[0][0];
            const uint64_t *viReady = &HV(m_viReady)[0];
            const uint64_t *accReady = &HV(m_accReady)[0];
            for (const HavenRtIdxOff &c : b.vfChecks) if (vfReady[c.idx] > c0 + c.off) return -1;
            for (const HavenRtIdxOff &c : b.viChecks) if (viReady[c.idx] > c0 + c.off) return -1;
            for (const HavenRtIdxOff &c : b.accChecks) if (accReady[c.idx] > c0 + c.off) return -1;
            if (b.fdivCheck >= 0 && HV(m_fdiv).valid && HV(m_fdiv).readyCycle > c0 + (uint64_t)b.fdivCheck) return -1;
            if (b.efuResCheck >= 0 && HV(m_efuResourceReady) > c0 + (uint64_t)b.efuResCheck) return -1;
            if (b.efuWaitCheck >= 0)
                for (const HavenScalarEntry &e : HV(m_efu)) if (e.valid && e.readyCycle > c0 + (uint64_t)b.efuWaitCheck) return -1;
        }
        constexpr size_t kMax = 256;
        bool fv[kMax];
        uint32_t fm[kMax], fs[kMax], fk[kMax];
        auto &s = HV(m_state);
        const size_t n = b.pairs.size();
        uint64_t c0Iter = c0;
        for (;;)
        {
        for (size_t k = 0; k < n; ++k)
        {
            const HavenRtPair &P = b.pairs[k];
            if (P.trivRun != 0u)
            {
                // pairs that only take a cycle (NOP / MOVE vf0, vf0)
                if (HV(m_xgkick).active)
                    for (uint32_t i = 0; i < P.trivRun; ++i) { ++HV(m_cycle); if (HV(m_xgkick).active) HV(progressXgkick)(); }
                else
                    HV(m_cycle) += P.trivRun;
                k += P.trivRun - 1u;
                continue;
            }
            if (!P.rare)
            {
                if (P.needQP)
                    havenBlkCommitQP(vu);
                if (P.needPc)
                    s.pc = P.pc;
                float oldU[4], oldL[4], oldA[4];
                if (P.uwRestore != 0u && P.hasU) std::memcpy(oldU, s.vf[P.uwReg], 16);
                if (P.lwRestore != 0u && P.hasL) std::memcpy(oldL, s.vf[P.lwReg], 16);
                if (P.accRestore != 0u && P.hasA) std::memcpy(oldA, s.acc, 16);
                P.up(vu, st, P.upper);
                havenRtLower(x, P);
                if (P.branchBackup)
                {
                    x.lsu.olderValid = HV(m_viBranchBackupValid) && x.lsu.valid;
                    x.lsu.olderReg = HV(m_viBranchBackupReg);
                    x.lsu.olderValue = HV(m_viBranchBackupValue);
                    x.lsu.valid = false;
                    HV(m_viBranchBackupValid) = false;
                }
                if (P.uwRestore != 0u && P.hasU)
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (P.uwRestore & (1u << c)) s.vf[P.uwReg][c] = oldU[c];
                if (P.lwRestore != 0u && P.hasL)
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (P.lwRestore & (1u << c)) s.vf[P.lwReg][c] = oldL[c];
                if (P.accRestore != 0u && P.hasA)
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (P.accRestore & (1u << c)) s.acc[c] = oldA[c];
                if (P.writtenVi)
                    s.vi[P.writtenVi] = static_cast<int16_t>(s.vi[P.writtenVi]);
                if (P.resetVf0)
                {
                    s.vf[0][0] = 0.0f; s.vf[0][1] = 0.0f; s.vf[0][2] = 0.0f; s.vf[0][3] = 1.0f;
                    s.vi[0] = 0;
                }
                ++HV(m_cycle);
                if (HV(m_xgkick).active) HV(progressXgkick)();
                continue;
            }
            for (uint32_t i = 0; i < P.stall; ++i)
            {
                ++HV(m_cycle);
                if (HV(m_xgkick).active) HV(progressXgkick)();
            }
            if (P.commitFlags)
            {
                havenBlkCommitFlags(vu, st);
                for (uint32_t i = P.flagCommitBegin; i < P.flagCommitEnd; ++i)
                {
                    const uint16_t j = b.flagCommits[i];
                    if (fv[j]) { s.mac = fm[j]; s.status = (s.status & 0xFF0u) | (fs[j] & 0xFu) | (((fs[j] & 0xFu) | fk[j]) << 6); }
                }
            }
            if (P.needQP)
                havenBlkCommitQP(vu);
            if (P.needPc)
                s.pc = P.pc;
            const int32_t oldVi = P.writtenVi ? s.vi[P.writtenVi] : 0;
            float oldU[4], oldL[4], oldA[4];
            if (P.hasU && P.uwRestore != 0u) std::memcpy(oldU, s.vf[P.uwReg], 16);
            if (P.hasL && P.lwRestore != 0u) std::memcpy(oldL, s.vf[P.lwReg], 16);
            if (P.hasA && P.accRestore != 0u) std::memcpy(oldA, s.acc, 16);
            if (P.iBit)
            {
                P.up(vu, st, P.upper);
                float imm;
                std::memcpy(&imm, &P.lower, 4);
                s.i = havenNorm(imm);
            }
            else if (P.shadowReg != 0u)
            {
                float oldVf[4], upperVf[4];
                std::memcpy(oldVf, s.vf[P.shadowReg], 16);
                P.up(vu, st, P.upper);
                std::memcpy(upperVf, s.vf[P.shadowReg], 16);
                std::memcpy(s.vf[P.shadowReg], oldVf, 16);
                havenRtLower(x, P);
                std::memcpy(s.vf[P.shadowReg], upperVf, 16);
            }
            else
            {
                P.up(vu, st, P.upper);
                havenRtLower(x, P);
            }
            if (P.live)
            {
                fv[k] = st.seqFlagValid;
                st.seqFlagValid = false;
                fm[k] = st.seqMac;
                fs[k] = st.seqStatus;
                fk[k] = st.seqSticky;
            }
            if (P.branchBackup)
            {
                x.lsu.olderValid = HV(m_viBranchBackupValid) && x.lsu.valid;
                x.lsu.olderReg = HV(m_viBranchBackupReg);
                x.lsu.olderValue = HV(m_viBranchBackupValue);
                x.lsu.valid = false;
                HV(m_viBranchBackupValid) = false;
            }
            if (P.hasU && P.uwRestore != 0u)
                for (uint32_t c = 0; c < 4u; ++c)
                    if (P.uwRestore & (1u << c)) s.vf[P.uwReg][c] = oldU[c];
            if (P.hasL && P.lwRestore != 0u)
                for (uint32_t c = 0; c < 4u; ++c)
                    if (P.lwRestore & (1u << c)) s.vf[P.lwReg][c] = oldL[c];
            if (P.hasA && P.accRestore != 0u)
                for (uint32_t c = 0; c < 4u; ++c)
                    if (P.accRestore & (1u << c)) s.acc[c] = oldA[c];
            if (P.writtenVi)
                s.vi[P.writtenVi] = static_cast<int16_t>(s.vi[P.writtenVi]);
            if (P.recordVi)
            {
                HV(recordViWriteForBranch)(P.writtenVi, oldVi);
                if (P.lsuInc) x.lsu.valid = true;
            }
            if (P.resetVf0)
            {
                s.vf[0][0] = 0.0f; s.vf[0][1] = 0.0f; s.vf[0][2] = 0.0f; s.vf[0][3] = 1.0f;
                s.vi[0] = 0;
            }
            if (P.tail)
            {
                s.pc = P.nextPc;
                if (s.branchPending)
                {
                    if (s.branchDelay == 0u) { s.pc = s.branchTarget & HV(microAddressMask)(); s.branchPending = false; }
                    else --s.branchDelay;
                }
            }
            ++HV(m_cycle);
            if (HV(m_xgkick).active) HV(progressXgkick)();
        }
        havenBlkCommitFlags(vu, st);
        for (const HavenRtFlagEnd &fe : b.endFlags)
        {
            const uint16_t j = fe.pair;
            if (!fv[j]) continue;
            if (fe.land <= b.total)
                s.mac = fm[j], s.status = (s.status & 0xFF0u) | (fs[j] & 0xFu) | (((fs[j] & 0xFu) | fk[j]) << 6);
            else
                havenBlkQueueFlag(vu, st, c0Iter + fe.land - kHavenFmacLatency, c0Iter + fe.land, fm[j], fs[j], fk[j]);
        }
        if (b.selfLoop && s.pc == b.pairs[0].pc && !s.branchPending && !s.haltAfterDelaySlot && !s.ebit &&
            HV(m_cycle) + b.total <= x.budgetEnd)
        {
            c0Iter = HV(m_cycle); // the loop branch was taken: next iteration, no entry check needed
            continue;
        }
        break;
        }
        const uint64_t c0Last = c0Iter;
        {
            uint64_t *vfReady = &HV(m_vfReady)[0][0];
            uint64_t *viReady = &HV(m_viReady)[0];
            uint64_t *accReady = &HV(m_accReady)[0];
            for (const HavenRtIdxOff &m : b.vfMarks) vfReady[m.idx] = c0Last + m.off;
            for (const HavenRtIdxOff &m : b.viMarks) viReady[m.idx] = c0Last + m.off;
            for (const HavenRtIdxOff &m : b.accMarks) accReady[m.idx] = c0Last + m.off;
        }
        st.writesDone = std::max<uint64_t>(st.writesDone, c0Last + b.writesDoneOff);
        s.cycles = HV(m_cycle);
        havenBlkEnd(vu, st);
        return 0;
    }
}
