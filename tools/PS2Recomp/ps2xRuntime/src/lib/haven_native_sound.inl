// haven-local (patch 39): Native PC sound (#9).
//
// Haven's sound driver is SCEE's MultiStream V5 as built into NUSOUND2.IRX (Traveller's Tales' variant,
// with SFX memory management). On the PS2 it runs on the IOP and drives the SPU2 through LIBSD.IRX; the EE
// sends it command lists over SIF RPC (SID 0x12345) every frame and reads back a status block.
//
// Here none of that is emulated any more:
//   * NUSOUND2.IRX is statically recompiled to C++ (tools/irx_recomp.py -> haven_nusound2_rec.inl), so the
//     driver's own logic (streams, SFX memory, looping SFX, key status, the status block the EE parses)
//     runs as native code, exactly as written, instead of on the R3000 interpreter.
//   * The IOP services it imports (threads, semaphores, the 60 Hz hard timer, sysmem, SIF DMA to the EE,
//     cdvdman sector reads, ioman, sysclib, printf) are small host implementations below. Disc reads go to
//     the native PC disc store (haven_native_disc.inl, patch 35).
//   * LIBSD + the SPU2 are replaced by the native SPU2 voice engine (haven_native_spu.inl), which the PC
//     audio callback renders at 48 kHz on the PC's own audio clock.
// LIBSD.IRX and SDRDRV.IRX are not loaded either (movie sound is already native, patch 34), so the
// emulated IOP has nothing left to run.
//
// Threading: the driver's code only ever runs while holding one mutex (the "IOP CPU"). The EE thread runs
// RPC requests, a host thread runs the driver's stream thread (StreamADPCM), and a host timer thread
// delivers the 60 Hz timer interrupt. Interrupts (timer, CD read done, SPU DMA done) are delivered at safe
// points, never in the middle of driver code, like on the single-core IOP.
//
// Controls:
//   PS2X_NATIVE_SOUND=0   old path (NUSOUND2/LIBSD/SDRDRV on the emulated IOP + emulated SPU2)
//   PS2X_SOUND_TRACE=1    log every IOP printf and RPC (otherwise the first 200 driver messages)
//   PS2X_SOUND_VOLUME=N   master volume in percent (default 100)
//   PS2X_SOUND_FOLLOW_GAME=0  sound always at full speed (default: follows the game's vblank rate below 57 vps)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "haven_native_spu.inl"

extern "C" bool havenNativeDiscResolvePathC(const char *rootHintUtf8, const char *ps2Path, char *hostPathBuf,
                                            size_t hostPathBufSize, uint64_t *sizeBytesOut, uint32_t *baseLbnOut,
                                            uint32_t *sectorsOut, uint32_t *entryIdxOut);
extern "C" bool havenNativeDiscReadLbn(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount);
extern "C" bool havenNativeDiscReadEntry(uint32_t entryIdx, uint64_t offsetBytes, uint8_t *dst, size_t byteCount,
                                         bool zeroPadTail, size_t *actualReadOut);

namespace haven_snd
{
    // ------------------------------------------------------------------ IOP memory & CPU state
    constexpr uint32_t kIopRamBytes = 2u * 1024u * 1024u;
    constexpr uint32_t kIopMask = kIopRamBytes - 1u;
    constexpr uint32_t kHeapBase = 0x00010000u, kHeapEnd = 0x001A0000u;   // AllocSysMemory arena
    constexpr uint32_t kThreadStacks = 0x001C0000u;                        // 3 x 64 KB
    constexpr uint32_t kIntrStackTop = 0x001F7F00u;
    constexpr uint32_t kRpcStackTop = 0x001FFF00u;

    struct IopCpu
    {
        uint32_t r[32] = {};
        uint32_t hi = 0, lo = 0;
    };

    static uint8_t *IOP_RAM = new uint8_t[kIopRamBytes + 16u]();

    inline uint8_t IOP_LB(uint32_t a) { return IOP_RAM[a & kIopMask]; }
    inline uint16_t IOP_LH(uint32_t a) { uint16_t v; std::memcpy(&v, IOP_RAM + (a & kIopMask), 2); return v; }
    inline uint32_t IOP_LW(uint32_t a) { uint32_t v; std::memcpy(&v, IOP_RAM + (a & kIopMask), 4); return v; }
    inline void IOP_SB(uint32_t a, uint8_t v) { IOP_RAM[a & kIopMask] = v; }
    inline void IOP_SH(uint32_t a, uint16_t v) { std::memcpy(IOP_RAM + (a & kIopMask), &v, 2); }
    inline void IOP_SW(uint32_t a, uint32_t v) { std::memcpy(IOP_RAM + (a & kIopMask), &v, 4); }

    inline uint32_t iopLWL(uint32_t a, uint32_t rt)
    {
        const uint32_t w = IOP_LW(a & ~3u);
        switch (a & 3u)
        {
        case 0: return (rt & 0x00FFFFFFu) | (w << 24);
        case 1: return (rt & 0x0000FFFFu) | (w << 16);
        case 2: return (rt & 0x000000FFu) | (w << 8);
        default: return w;
        }
    }
    inline uint32_t iopLWR(uint32_t a, uint32_t rt)
    {
        const uint32_t w = IOP_LW(a & ~3u);
        switch (a & 3u)
        {
        case 0: return w;
        case 1: return (rt & 0xFF000000u) | (w >> 8);
        case 2: return (rt & 0xFFFF0000u) | (w >> 16);
        default: return (rt & 0xFFFFFF00u) | (w >> 24);
        }
    }
    inline void iopSWL(uint32_t a, uint32_t rt)
    {
        const uint32_t al = a & ~3u;
        const uint32_t m = IOP_LW(al);
        uint32_t w;
        switch (a & 3u)
        {
        case 0: w = (m & 0xFFFFFF00u) | (rt >> 24); break;
        case 1: w = (m & 0xFFFF0000u) | (rt >> 16); break;
        case 2: w = (m & 0xFF000000u) | (rt >> 8); break;
        default: w = rt; break;
        }
        IOP_SW(al, w);
    }
    inline void iopSWR(uint32_t a, uint32_t rt)
    {
        const uint32_t al = a & ~3u;
        const uint32_t m = IOP_LW(al);
        uint32_t w;
        switch (a & 3u)
        {
        case 0: w = rt; break;
        case 1: w = (m & 0x000000FFu) | (rt << 8); break;
        case 2: w = (m & 0x0000FFFFu) | (rt << 16); break;
        default: w = (m & 0x00FFFFFFu) | (rt << 24); break;
        }
        IOP_SW(al, w);
    }
    inline void iopDiv(IopCpu &c, uint32_t a, uint32_t b)
    {
        const int32_t n = static_cast<int32_t>(a), d = static_cast<int32_t>(b);
        if (d == 0)
        {
            c.lo = n < 0 ? 1u : 0xFFFFFFFFu;
            c.hi = a;
        }
        else if (n == INT32_MIN && d == -1)
        {
            c.lo = a;
            c.hi = 0;
        }
        else
        {
            c.lo = static_cast<uint32_t>(n / d);
            c.hi = static_cast<uint32_t>(n % d);
        }
    }
    inline void iopDivu(IopCpu &c, uint32_t a, uint32_t b)
    {
        if (b == 0)
        {
            c.lo = 0xFFFFFFFFu;
            c.hi = a;
        }
        else
        {
            c.lo = a / b;
            c.hi = a % b;
        }
    }

    void slog(const char *fmt, ...);
    void iopBadJump(uint32_t from, uint32_t to) { slog("BAD JUMP from 0x%06x to 0x%08x (ignored)\n", from, to); }
    void iopSyscall(IopCpu &, uint32_t at) { slog("syscall at 0x%06x (ignored)\n", at); }
    void iopBreak(IopCpu &, uint32_t at) { slog("break at 0x%06x (ignored)\n", at); }
    void iopCop0(IopCpu &, uint32_t w) { (void)w; }

    // ------------------------------------------------------------------ kernel state
    struct PendingEvent
    {
        enum Kind { CdDone, SdTransDone } kind;
        uint32_t arg;
    };

    struct CdRequest { uint32_t lsn, sectors, buf; };

    struct Kernel
    {
        std::mutex cpu;                 // held while driver code runs
        std::condition_variable cv;     // semaphore / registration waits
        struct Sema { int count = 0; int max = 1; };
        std::vector<Sema> semas;
        struct Thread { uint32_t entry = 0, stackTop = 0, prio = 0; bool started = false; };
        std::vector<Thread> threads;   // id = index + 1
        std::deque<PendingEvent> pending;
        std::map<uint32_t, uint32_t> allocs; // address -> size
        // timer
        uint32_t timerHandler = 0, timerArg = 0, timerCompare = 0;
        bool timerRunning = false;
        bool timerThreadStarted = false;
        // cdvd / libsd callbacks
        uint32_t cdCallback = 0;
        bool cdBusy = false, cdWorkerStarted = false;
        std::deque<CdRequest> cdQueue;
        std::condition_variable cdCv;
        uint32_t transHandler[2] = {0, 0}, transArg[2] = {0, 0};
        // RPC server registered by the driver
        uint32_t rpcSid = 0, rpcFunc = 0, rpcBuf = 0;
        // EE RAM for IOP -> EE DMA
        uint8_t *eeRam = nullptr;
        // ioman files
        struct File { uint32_t entry = UINT32_MAX; uint64_t pos = 0, size = 0; bool used = false; };
        File files[16];
        // stats
        std::atomic<uint64_t> rpcCalls{0}, rpcNanos{0}, cdReads{0}, cdBytes{0}, timerTicks{0}, voiceTrans{0};
        int printfLines = 0;
        bool loaded = false, failed = false;
        IopCpu intrCtx;
    };

    inline Kernel &K()
    {
        static Kernel *k = new Kernel(); // never destroyed: driver threads outlive static destructors
        return *k;
    }

    thread_local std::unique_lock<std::mutex> *tl_lock = nullptr;
    thread_local uint32_t tl_threadId = 0;

    bool envTrue(const char *name, bool def)
    {
        const char *e = std::getenv(name);
        if (!e || !*e)
            return def;
        return !(e[0] == '0' || e[0] == 'n' || e[0] == 'N' || e[0] == 'f' || e[0] == 'F' ||
                 ((e[0] == 'o' || e[0] == 'O') && (e[1] == 'f' || e[1] == 'F')));
    }

    bool traceOn()
    {
        static const bool on = envTrue("PS2X_SOUND_TRACE", false);
        return on;
    }

    void slog(const char *fmt, ...)
    {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        std::fprintf(stderr, "[haven-sound] %s", buf);
    }

    // ------------------------------------------------------------------ recompiled driver
    // dispatch() of the recompiled module, forward declared for the HLE functions
    namespace nus2_fwd { void call(IopCpu &c, uint32_t addr); }

    // HLE helpers
    inline uint32_t arg(IopCpu &c, int i) { return i < 4 ? c.r[4 + i] : IOP_LW(c.r[29] + 16u + 4u * static_cast<uint32_t>(i - 4)); }
    inline void ret(IopCpu &c, uint32_t v) { c.r[2] = v; }
    std::string iopString(uint32_t a, size_t max = 512)
    {
        std::string s;
        for (size_t i = 0; i < max; ++i)
        {
            const char ch = static_cast<char>(IOP_LB(a + static_cast<uint32_t>(i)));
            if (!ch)
                break;
            s.push_back(ch);
        }
        return s;
    }

    void deliverPending();

    // Calls driver code at `addr` on the interrupt stack (caller holds the CPU lock).
    uint32_t callIntr(uint32_t addr, uint32_t a0, uint32_t a1)
    {
        IopCpu &c = K().intrCtx;
        c = IopCpu{};
        c.r[29] = kIntrStackTop;
        c.r[4] = a0;
        c.r[5] = a1;
        c.r[31] = 0;
        nus2_fwd::call(c, addr);
        return c.r[2];
    }

    void deliverPending()
    {
        Kernel &k = K();
        while (!k.pending.empty())
        {
            const PendingEvent ev = k.pending.front();
            k.pending.pop_front();
            if (ev.kind == PendingEvent::CdDone)
            {
                if (k.cdCallback)
                    callIntr(k.cdCallback, ev.arg, 0);
            }
            else if (ev.kind == PendingEvent::SdTransDone)
            {
                const uint32_t ch = ev.arg & 1u;
                if (k.transHandler[ch])
                    callIntr(k.transHandler[ch], ch, k.transArg[ch]);
            }
        }
    }

    // Releases the CPU for a moment (other IOP threads / interrupts may run), like a thread switch.
    void yieldCpu()
    {
        deliverPending();
        if (tl_lock && tl_lock->owns_lock())
        {
            tl_lock->unlock();
            std::this_thread::yield();
            tl_lock->lock();
        }
        deliverPending();
    }

    // ------------------------------------------------------------------ threads / semaphores / timer
    void threadMain(uint32_t id)
    {
        Kernel &k = K();
        std::unique_lock<std::mutex> lk(k.cpu);
        tl_lock = &lk;
        tl_threadId = id;
        const Kernel::Thread t = k.threads[id - 1u];
        IopCpu c{};
        c.r[29] = t.stackTop;
        c.r[31] = 0;
        slog("IOP thread %u started (entry 0x%06x)\n", id, t.entry);
        nus2_fwd::call(c, t.entry);
        slog("IOP thread %u returned\n", id);
        tl_lock = nullptr;
    }

    void timerMain()
    {
        Kernel &k = K();
        auto next = std::chrono::steady_clock::now();
        for (;;)
        {
            uint32_t compare;
            {
                std::lock_guard<std::mutex> g(k.cpu);
                compare = k.timerCompare;
            }
            // IOP system clock: 36.864 MHz
            const double us = compare ? static_cast<double>(compare) / 36.864 : 16666.0;
            next += std::chrono::microseconds(static_cast<int64_t>(us < 1000.0 ? 1000.0 : us));
            const auto now = std::chrono::steady_clock::now();
            if (next < now - std::chrono::milliseconds(100))
                next = now; // fell far behind (debugger / sleep): don't burst
            std::this_thread::sleep_until(next);
            std::unique_lock<std::mutex> lk(k.cpu);
            tl_lock = &lk;
            if (k.timerRunning && k.timerHandler)
            {
                k.timerTicks.fetch_add(1u, std::memory_order_relaxed);
                const uint32_t nc = callIntr(k.timerHandler, k.timerArg, 0);
                if (nc == 0u)
                    k.timerRunning = false;
                else
                    k.timerCompare = nc;
            }
            deliverPending();
            tl_lock = nullptr;
            lk.unlock();
            // No PC audio device (or its callback stalled): keep the SPU's clock running so voices still
            // finish and streams still advance - the driver and the game wait on both.
            const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count();
            const int64_t last = haven_spu::spu().lastRenderNs.load(std::memory_order_relaxed);
            if (k.loaded && nowNs - last > 150000000LL)
            {
                const size_t frames = (std::min<size_t>)(static_cast<size_t>(us * 0.048 + 0.5), 4800u);
                static int16_t *discard = new int16_t[2u * 4800u]; // never freed: this thread outlives statics
                std::memset(discard, 0, 2u * frames * sizeof(int16_t));
                haven_spu::spu().render(discard, frames, false);
            }
        }
    }

    // thbase
    void hle_thbase_CreateThread(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t p = arg(c, 0);
        Kernel::Thread t;
        t.entry = IOP_LW(p + 8u);
        t.prio = IOP_LW(p + 16u);
        const uint32_t idx = static_cast<uint32_t>(k.threads.size());
        t.stackTop = kThreadStacks + (idx + 1u) * 0x10000u - 0x100u;
        if (idx >= 3u)
        {
            slog("CreateThread: too many threads\n");
            ret(c, static_cast<uint32_t>(-400));
            return;
        }
        k.threads.push_back(t);
        ret(c, idx + 1u);
    }
    void hle_thbase_StartThread(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t id = arg(c, 0);
        if (id == 0u || id > k.threads.size() || k.threads[id - 1u].started)
        {
            ret(c, static_cast<uint32_t>(-407));
            return;
        }
        k.threads[id - 1u].started = true;
        std::thread(threadMain, id).detach(); // runs once the caller releases the CPU
        ret(c, 0);
    }
    void hle_thbase_GetThreadId(IopCpu &c) { ret(c, tl_threadId ? tl_threadId : 0x100u); }
    void hle_thbase_DelayThread(IopCpu &c)
    {
        (void)c;
        yieldCpu(); // short delays (KON/KOFF spacing) only need a thread switch; the SPU latches at once
        ret(c, 0);
    }
    void hle_thbase_USec2SysClock(IopCpu &c)
    {
        const uint64_t clk = static_cast<uint64_t>(arg(c, 0)) * 36864u / 1000u;
        IOP_SW(arg(c, 1), static_cast<uint32_t>(clk));
        IOP_SW(arg(c, 1) + 4u, static_cast<uint32_t>(clk >> 32));
        ret(c, 0);
    }

    // thsemap
    void hle_thsemap_CreateSema(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t p = arg(c, 0);
        Kernel::Sema s;
        s.count = static_cast<int32_t>(IOP_LW(p + 8u));
        s.max = static_cast<int32_t>(IOP_LW(p + 12u));
        if (s.max <= 0)
            s.max = 1;
        k.semas.push_back(s);
        ret(c, static_cast<uint32_t>(k.semas.size()));
    }
    void signalSema(uint32_t id)
    {
        Kernel &k = K();
        if (id == 0u || id > k.semas.size())
            return;
        Kernel::Sema &s = k.semas[id - 1u];
        if (s.count < s.max)
            ++s.count;
        k.cv.notify_all();
    }
    void hle_thsemap_SignalSema(IopCpu &c) { signalSema(arg(c, 0)); ret(c, 0); }
    void hle_thsemap_iSignalSema(IopCpu &c) { signalSema(arg(c, 0)); ret(c, 0); }
    void hle_thsemap_WaitSema(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t id = arg(c, 0);
        if (id == 0u || id > k.semas.size() || !tl_lock)
        {
            ret(c, static_cast<uint32_t>(-408));
            return;
        }
        for (;;)
        {
            deliverPending();
            Kernel::Sema &s = k.semas[id - 1u];
            if (s.count > 0)
            {
                --s.count;
                break;
            }
            k.cv.wait(*tl_lock);
        }
        ret(c, 0);
    }

    // timrman
    void hle_timrman_AllocHardTimer(IopCpu &c) { ret(c, 1u); }
    void hle_timrman_SetTimerHandler(IopCpu &c)
    {
        Kernel &k = K();
        k.timerCompare = arg(c, 1);
        k.timerHandler = arg(c, 2);
        k.timerArg = arg(c, 3);
        ret(c, 0);
    }
    void hle_timrman_SetupHardTimer(IopCpu &c) { ret(c, 0); }
    void hle_timrman_StartHardTimer(IopCpu &c)
    {
        Kernel &k = K();
        k.timerRunning = true;
        if (!k.timerThreadStarted)
        {
            k.timerThreadStarted = true;
            std::thread(timerMain).detach();
        }
        ret(c, 0);
    }

    // intrman
    void hle_intrman_CpuSuspendIntr(IopCpu &c)
    {
        if (arg(c, 0))
            IOP_SW(arg(c, 0), 0);
        ret(c, 0);
    }
    void hle_intrman_CpuResumeIntr(IopCpu &c) { ret(c, 0); }

    // sysmem
    uint32_t allocMem(uint32_t size)
    {
        Kernel &k = K();
        size = (size + 255u) & ~255u;
        uint32_t cur = kHeapBase;
        for (const auto &a : k.allocs)
        {
            if (a.first >= cur + size)
                break;
            cur = (std::max)(cur, (a.first + a.second + 255u) & ~255u);
        }
        if (cur + size > kHeapEnd)
            return 0;
        k.allocs[cur] = size;
        std::memset(IOP_RAM + cur, 0, size);
        return cur;
    }
    void hle_sysmem_AllocSysMemory(IopCpu &c)
    {
        const uint32_t a = allocMem(arg(c, 1));
        if (!a)
            slog("AllocSysMemory(0x%x) failed\n", arg(c, 1));
        ret(c, a);
    }
    void hle_sysmem_FreeSysMemory(IopCpu &c)
    {
        Kernel &k = K();
        auto it = k.allocs.find(arg(c, 0) & kIopMask);
        if (it == k.allocs.end())
        {
            ret(c, static_cast<uint32_t>(-1));
            return;
        }
        k.allocs.erase(it);
        ret(c, 0);
    }
    void hle_sysmem_QueryMaxFreeMemSize(IopCpu &c)
    {
        Kernel &k = K();
        uint32_t best = 0, cur = kHeapBase;
        for (const auto &a : k.allocs)
        {
            if (a.first > cur)
                best = (std::max)(best, a.first - cur);
            cur = (std::max)(cur, a.first + a.second);
        }
        if (kHeapEnd > cur)
            best = (std::max)(best, kHeapEnd - cur);
        ret(c, best);
    }

    // sifman / sifcmd
    void hle_sifman_sceSifInit(IopCpu &c) { ret(c, 0); }
    void hle_sifman_sceSifCheckInit(IopCpu &c) { ret(c, 1); }
    void hle_sifman_sceSifSetDma(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t list = arg(c, 0), count = arg(c, 1);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t src = IOP_LW(list + i * 16u), dst = IOP_LW(list + i * 16u + 4u), size = IOP_LW(list + i * 16u + 8u);
            const uint32_t phys = dst & 0x01FFFFFFu;
            if (!k.eeRam || phys + size > 0x02000000u || size > kIopRamBytes)
                continue;
            for (uint32_t b = 0; b < size; ++b)
                k.eeRam[phys + b] = IOP_LB(src + b);
        }
        ret(c, count ? 1u : 0u);
    }
    void hle_sifman_sceSifDmaStat(IopCpu &c) { ret(c, static_cast<uint32_t>(-1)); } // finished
    void hle_sifcmd_sceSifInitRpc(IopCpu &c) { ret(c, 0); }
    void hle_sifcmd_sceSifSetRpcQueue(IopCpu &c) { ret(c, 0); }
    void hle_sifcmd_sceSifRegisterRpc(IopCpu &c)
    {
        Kernel &k = K();
        k.rpcSid = arg(c, 1);
        k.rpcFunc = arg(c, 2);
        k.rpcBuf = arg(c, 3);
        slog("driver RPC server SID 0x%x registered (func 0x%06x, buffer 0x%06x)\n", k.rpcSid, k.rpcFunc, k.rpcBuf);
        k.cv.notify_all();
        ret(c, 0);
    }
    void hle_sifcmd_sceSifRpcLoop(IopCpu &c)
    {
        // RPC requests are served on the EE thread (havenNativeSoundRpc), so this thread just parks.
        Kernel &k = K();
        for (;;)
            k.cv.wait(*tl_lock);
        (void)c;
    }

    // stdio: printf with the IOP's varargs (a1..a3, then the stack)
    void hle_stdio_printf(IopCpu &c)
    {
        Kernel &k = K();
        if (!traceOn() && k.printfLines >= 200)
        {
            ret(c, 0);
            return;
        }
        const std::string fmt = iopString(arg(c, 0), 1024);
        std::string out;
        int ai = 1;
        for (size_t i = 0; i < fmt.size(); ++i)
        {
            if (fmt[i] != '%')
            {
                out.push_back(fmt[i]);
                continue;
            }
            size_t j = i + 1;
            std::string spec = "%";
            while (j < fmt.size() && std::strchr("-+ #0123456789.l", fmt[j]))
            {
                if (fmt[j] != 'l')
                    spec.push_back(fmt[j]);
                ++j;
            }
            if (j >= fmt.size())
                break;
            const char conv = fmt[j];
            char tmp[256];
            if (conv == '%')
                out.push_back('%');
            else if (conv == 's')
            {
                spec.push_back('s');
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), iopString(arg(c, ai++), 200).c_str());
                out += tmp;
            }
            else if (std::strchr("diuxXcop", conv))
            {
                spec.push_back(conv == 'p' ? 'x' : conv);
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), arg(c, ai++));
                out += tmp;
            }
            else
                out.push_back(conv);
            i = j;
        }
        // the driver prints line by line; keep one log line per message
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
            out.pop_back();
        if (!out.empty())
        {
            ++k.printfLines;
            slog("iop: %s\n", out.c_str());
        }
        ret(c, static_cast<uint32_t>(out.size()));
    }

    // sysclib
    void hle_sysclib_memcpy(IopCpu &c)
    {
        const uint32_t d = arg(c, 0), s = arg(c, 1), n = arg(c, 2);
        for (uint32_t i = 0; i < n && i < kIopRamBytes; ++i)
            IOP_SB(d + i, IOP_LB(s + i));
        ret(c, d);
    }
    void hle_sysclib_memset(IopCpu &c)
    {
        const uint32_t d = arg(c, 0), v = arg(c, 1), n = arg(c, 2);
        for (uint32_t i = 0; i < n && i < kIopRamBytes; ++i)
            IOP_SB(d + i, static_cast<uint8_t>(v));
        ret(c, d);
    }
    void hle_sysclib_strlen(IopCpu &c)
    {
        uint32_t n = 0;
        while (IOP_LB(arg(c, 0) + n) && n < kIopRamBytes)
            ++n;
        ret(c, n);
    }
    void hle_sysclib_strcpy(IopCpu &c)
    {
        const uint32_t d = arg(c, 0), s = arg(c, 1);
        uint32_t i = 0;
        for (;; ++i)
        {
            const uint8_t ch = IOP_LB(s + i);
            IOP_SB(d + i, ch);
            if (!ch || i > 4096u)
                break;
        }
        ret(c, d);
    }
    void hle_sysclib_strcat(IopCpu &c)
    {
        const uint32_t d = arg(c, 0), s = arg(c, 1);
        uint32_t e = 0;
        while (IOP_LB(d + e) && e < 4096u)
            ++e;
        for (uint32_t i = 0;; ++i)
        {
            const uint8_t ch = IOP_LB(s + i);
            IOP_SB(d + e + i, ch);
            if (!ch || i > 4096u)
                break;
        }
        ret(c, d);
    }
    void hle_sysclib_strncmp(IopCpu &c)
    {
        const uint32_t a = arg(c, 0), b = arg(c, 1), n = arg(c, 2);
        int r = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint8_t x = IOP_LB(a + i), y = IOP_LB(b + i);
            if (x != y)
            {
                r = static_cast<int>(x) - static_cast<int>(y);
                break;
            }
            if (!x)
                break;
        }
        ret(c, static_cast<uint32_t>(r));
    }
    void hle_sysclib_strstr(IopCpu &c)
    {
        const std::string hay = iopString(arg(c, 0), 4096), needle = iopString(arg(c, 1), 4096);
        const size_t p = hay.find(needle);
        ret(c, p == std::string::npos ? 0u : arg(c, 0) + static_cast<uint32_t>(p));
    }

    // ------------------------------------------------------------------ disc (cdvdman + ioman)
    std::string stripDevice(const std::string &path)
    {
        std::string p = path;
        const size_t colon = p.find(':');
        if (colon != std::string::npos && colon < 8)
            p = p.substr(colon + 1);
        return p;
    }

    void hle_cdvdman_sceCdInit(IopCpu &c) { ret(c, 1); }
    void hle_cdvdman_sceCdMmode(IopCpu &c) { ret(c, 1); }
    void hle_cdvdman_sceCdDiskReady(IopCpu &c) { ret(c, 2); } // SCECdComplete
    void hle_cdvdman_sceCdSync(IopCpu &c)
    {
        // mode 0 waits for the drive, mode 1 polls (1 = busy)
        Kernel &k = K();
        if (arg(c, 0) == 0u)
        {
            while (k.cdBusy && tl_lock)
                k.cv.wait(*tl_lock);
            ret(c, 0);
            return;
        }
        ret(c, k.cdBusy ? 1u : 0u);
    }
    void hle_cdvdman_sceCdCallback(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t old = k.cdCallback;
        k.cdCallback = arg(c, 0);
        ret(c, old);
    }
    void hle_cdvdman_sceCdSearchFile(IopCpu &c)
    {
        const uint32_t fp = arg(c, 0);
        const std::string name = iopString(arg(c, 1), 256);
        uint64_t size = 0;
        uint32_t lbn = 0, sectors = 0, idx = 0;
        if (!havenNativeDiscResolvePathC(nullptr, stripDevice(name).c_str(), nullptr, 0, &size, &lbn, &sectors, &idx))
        {
            slog("sceCdSearchFile: %s not found\n", name.c_str());
            ret(c, 0);
            return;
        }
        IOP_SW(fp + 0u, lbn);
        IOP_SW(fp + 4u, static_cast<uint32_t>(size));
        std::string leaf = name;
        const size_t sl = leaf.find_last_of("\\/");
        if (sl != std::string::npos)
            leaf = leaf.substr(sl + 1);
        for (uint32_t i = 0; i < 16u; ++i)
            IOP_SB(fp + 8u + i, i < leaf.size() ? static_cast<uint8_t>(leaf[i]) : 0u);
        for (uint32_t i = 0; i < 8u; ++i)
            IOP_SB(fp + 24u + i, 0);
        if (traceOn())
            slog("sceCdSearchFile %s -> lsn 0x%x size %llu\n", name.c_str(), lbn, static_cast<unsigned long long>(size));
        ret(c, 1);
    }
    void hle_cdvdman_sceCdSeek(IopCpu &c)
    {
        K().pending.push_back({PendingEvent::CdDone, 4u}); // SCECdFuncSeek
        ret(c, 1);
    }
    // Disc reads run on a worker thread, off the driver lock, like the real CD DMA: the driver only looks
    // at the buffer after its CD callback, so the EE's per-frame RPC never waits for the PC's disk.
    void cdWorkerMain();
    void hle_cdvdman_sceCdRead(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t lsn = arg(c, 0), sectors = arg(c, 1), buf = arg(c, 2) & kIopMask;
        const size_t bytes = static_cast<size_t>(sectors) * 2048u;
        if (buf + bytes > kIopRamBytes || k.cdBusy)
        {
            slog("sceCdRead: %s (lsn 0x%x, %u sectors, buffer 0x%x)\n", k.cdBusy ? "drive busy" : "buffer outside IOP RAM",
                 lsn, sectors, buf);
            ret(c, 0);
            return;
        }
        k.cdBusy = true;
        k.cdQueue.push_back({lsn, sectors, buf});
        if (!k.cdWorkerStarted)
        {
            k.cdWorkerStarted = true;
            std::thread(cdWorkerMain).detach();
        }
        k.cdCv.notify_all();
        ret(c, 1);
    }
    void cdWorkerMain()
    {
        Kernel &k = K();
        std::unique_lock<std::mutex> lk(k.cpu);
        tl_lock = &lk;
        for (;;)
        {
            k.cdCv.wait(lk, [&] { return !k.cdQueue.empty(); });
            const CdRequest rq = k.cdQueue.front();
            k.cdQueue.pop_front();
            const size_t bytes = static_cast<size_t>(rq.sectors) * 2048u;
            lk.unlock();
            const bool ok = havenNativeDiscReadLbn(rq.lsn, rq.sectors, IOP_RAM + rq.buf, bytes);
            if (!ok)
                std::memset(IOP_RAM + rq.buf, 0, bytes);
            lk.lock();
            if (!ok)
                slog("sceCdRead: lsn 0x%x (%u sectors) not on the disc\n", rq.lsn, rq.sectors);
            k.cdReads.fetch_add(1u, std::memory_order_relaxed);
            k.cdBytes.fetch_add(bytes, std::memory_order_relaxed);
            k.cdBusy = false;
            k.pending.push_back({PendingEvent::CdDone, 1u}); // SCECdFuncRead
            deliverPending();
            k.cv.notify_all();
        }
    }

    void hle_ioman_open(IopCpu &c)
    {
        Kernel &k = K();
        const std::string name = iopString(arg(c, 0), 256);
        uint64_t size = 0;
        uint32_t lbn = 0, sectors = 0, idx = 0;
        if (!havenNativeDiscResolvePathC(nullptr, stripDevice(name).c_str(), nullptr, 0, &size, &lbn, &sectors, &idx))
        {
            slog("open: %s not found\n", name.c_str());
            ret(c, static_cast<uint32_t>(-2));
            return;
        }
        for (int i = 0; i < 16; ++i)
        {
            if (!k.files[i].used)
            {
                k.files[i] = {idx, 0, size, true};
                ret(c, static_cast<uint32_t>(i + 3));
                return;
            }
        }
        ret(c, static_cast<uint32_t>(-24));
    }
    void hle_ioman_close(IopCpu &c)
    {
        const uint32_t fd = arg(c, 0) - 3u;
        if (fd < 16u)
            K().files[fd].used = false;
        ret(c, 0);
    }
    void hle_ioman_read(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t fd = arg(c, 0) - 3u, buf = arg(c, 1) & kIopMask, n = arg(c, 2);
        if (fd >= 16u || !k.files[fd].used || buf + n > kIopRamBytes)
        {
            ret(c, static_cast<uint32_t>(-9));
            return;
        }
        Kernel::File &f = k.files[fd];
        const uint64_t avail = f.pos < f.size ? f.size - f.pos : 0u;
        const size_t want = static_cast<size_t>((std::min<uint64_t>)(n, avail));
        size_t got = 0;
        if (want && !havenNativeDiscReadEntry(f.entry, f.pos, IOP_RAM + buf, want, false, &got))
            got = 0;
        f.pos += got;
        ret(c, static_cast<uint32_t>(got));
    }
    void hle_ioman_lseek(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t fd = arg(c, 0) - 3u;
        const int32_t off = static_cast<int32_t>(arg(c, 1));
        const uint32_t whence = arg(c, 2);
        if (fd >= 16u || !k.files[fd].used)
        {
            ret(c, static_cast<uint32_t>(-9));
            return;
        }
        Kernel::File &f = k.files[fd];
        int64_t p = whence == 0 ? off : (whence == 1 ? static_cast<int64_t>(f.pos) + off : static_cast<int64_t>(f.size) + off);
        if (p < 0)
            p = 0;
        f.pos = static_cast<uint64_t>(p);
        ret(c, static_cast<uint32_t>(f.pos));
    }

    // ------------------------------------------------------------------ libsd -> native SPU2
    haven_spu::Spu2 &S() { return haven_spu::spu(); }

    void hle_libsd_sceSdInit(IopCpu &c)
    {
        S().reset();
        // The first user address (0x5000) holds a silent looping block: the driver ends looping SFX by pointing
        // their loop address there (SOUND_UpdateLoopingSFX) before keying them off.
        const uint8_t silentLoop[16] = {0x00, 0x07};
        S().writeRam(0x5000u, silentLoop, sizeof(silentLoop));
        ret(c, 0);
    }
    void hle_libsd_sceSdSetParam(IopCpu &c) { S().setParam(arg(c, 0) & 0xFFFFu, arg(c, 1)); ret(c, 0); }
    void hle_libsd_sceSdGetParam(IopCpu &c) { ret(c, S().getParam(arg(c, 0) & 0xFFFFu)); }
    void hle_libsd_sceSdSetSwitch(IopCpu &c) { S().setSwitch(arg(c, 0) & 0xFFFFu, arg(c, 1)); ret(c, 0); }
    void hle_libsd_sceSdGetSwitch(IopCpu &c) { ret(c, S().getSwitch(arg(c, 0) & 0xFFFFu)); }
    void hle_libsd_sceSdSetAddr(IopCpu &c) { S().setAddr(arg(c, 0) & 0xFFFFu, arg(c, 1)); ret(c, 0); }
    void hle_libsd_sceSdGetAddr(IopCpu &c) { ret(c, S().getAddr(arg(c, 0) & 0xFFFFu)); }
    void hle_libsd_sceSdSetCoreAttr(IopCpu &c) { S().setCoreAttr(arg(c, 0) & 0xFFFFu, arg(c, 1)); ret(c, 0); }
    void hle_libsd_sceSdProcBatch(IopCpu &c)
    {
        const uint32_t batch = arg(c, 0), rets = arg(c, 1), num = arg(c, 2);
        uint32_t done = 0;
        for (uint32_t i = 0; i < num; ++i)
        {
            const uint32_t e = batch + i * 8u;
            const uint16_t func = IOP_LH(e), entry = IOP_LH(e + 2u);
            const uint32_t value = IOP_LW(e + 4u);
            uint32_t r = 0;
            switch (func)
            {
            case 1: S().setParam(entry, value); break;
            case 2: S().setSwitch(entry, value); break;
            case 3: S().setAddr(entry, value); break;
            case 4: S().setCoreAttr(entry, value); break;
            case 5: IOP_SW(value, entry); break;               // SD_BWRITEIOP
            case 6: { const uint16_t v16 = entry; S().writeRam(value, reinterpret_cast<const uint8_t *>(&v16), 2); break; }
            case 7: r = value; break;                          // SD_BRETURN
            case 0x11: r = S().getParam(entry); break;
            case 0x12: r = S().getSwitch(entry); break;
            case 0x13: r = S().getAddr(entry); break;
            case 0x14: r = S().getCoreAttr(entry); break;
            default: break;
            }
            if (rets)
                IOP_SW(rets + i * 4u, r);
            ++done;
        }
        ret(c, done);
    }
    void hle_libsd_sceSdVoiceTrans(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t ch = arg(c, 0) & 1u, mode = arg(c, 1), iop = arg(c, 2) & kIopMask, spu = arg(c, 3), size = arg(c, 4);
        const uint32_t n = (std::min)(size, kIopRamBytes - iop);
        if ((mode & 3u) == 0u)
            S().writeRam(spu, IOP_RAM + iop, n);
        else if ((mode & 3u) == 1u)
            S().readRam(spu, IOP_RAM + iop, n);
        else
        {
            ret(c, 0);
            return;
        }
        k.voiceTrans.fetch_add(1u, std::memory_order_relaxed);
        k.pending.push_back({PendingEvent::SdTransDone, ch});
        ret(c, size);
    }
    void hle_libsd_sceSdVoiceTransStatus(IopCpu &c) { ret(c, 1); } // transfers finish at once
    void hle_libsd_sceSdBlockTrans(IopCpu &c)
    {
        const uint32_t ch = arg(c, 0), mode = arg(c, 1), iop = arg(c, 2) & kIopMask, size = arg(c, 3);
        const uint32_t start = (mode & 3u) == 3u ? arg(c, 4) : 0u;
        ret(c, S().blockTrans(static_cast<int>(ch & 1u), mode, iop, size, start));
    }
    void hle_libsd_sceSdBlockTransStatus(IopCpu &c) { ret(c, S().blockTransStatus(static_cast<int>(arg(c, 0) & 1u))); }
    void hle_libsd_sceSdSetEffectAttr(IopCpu &c)
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            slog("reverb requested (mode %u) - not modelled, dry sound only\n", IOP_LW(arg(c, 1) + 4u));
        }
        ret(c, 0);
    }
    void hle_libsd_sceSdClearEffectWorkArea(IopCpu &c) { ret(c, 0); }
    void hle_libsd_sceSdSetTransIntrHandler(IopCpu &c)
    {
        Kernel &k = K();
        const uint32_t ch = arg(c, 0) & 1u;
        const uint32_t old = k.transHandler[ch];
        k.transHandler[ch] = arg(c, 1);
        k.transArg[ch] = arg(c, 2);
        ret(c, old);
    }

#include "haven_nusound2_rec.inl"

    namespace nus2_fwd
    {
        void call(IopCpu &c, uint32_t addr) { nus2::dispatch(c, addr); }
    }

    // ------------------------------------------------------------------ module load / RPC
    constexpr uint32_t kDriverIrxSize = 157513u; // NUSOUND2.IRX the recompiled code was made from

    bool loadDriver(uint64_t irxSize)
    {
        Kernel &k = K();
        if (k.loaded)
            return true;
        if (k.failed)
            return false;
        if (irxSize != 0u && irxSize != kDriverIrxSize)
        {
            slog("NUSOUND2.IRX on the disc is %llu bytes, recompiled driver is for %u bytes - using the emulated IOP\n",
                 static_cast<unsigned long long>(irxSize), kDriverIrxSize);
            k.failed = true;
            return false;
        }
        {
            std::unique_lock<std::mutex> lk(k.cpu);
            tl_lock = &lk;
            std::memset(IOP_RAM, 0, kIopRamBytes);
            std::memcpy(IOP_RAM + nus2::kBase, nus2::kImage, nus2::kImageInitSize);
            haven_spu::spu().iopRam = IOP_RAM;
            haven_spu::spu().iopMask = kIopMask;
            IopCpu c{};
            c.r[29] = kRpcStackTop;
            c.r[31] = 0;
            nus2::dispatch(c, nus2::kSym_start); // module entry: starts its RPC thread
            const int32_t rc = static_cast<int32_t>(c.r[2]);
            deliverPending();
            tl_lock = nullptr;
            if (rc != 0)
            {
                slog("driver start() returned %d\n", rc);
            }
        }
        // wait for the driver's RPC thread to register its server
        {
            std::unique_lock<std::mutex> lk(k.cpu);
            k.cv.wait_for(lk, std::chrono::seconds(2), [&] { return k.rpcFunc != 0u; });
            if (k.rpcFunc == 0u)
            {
                slog("driver did not register its RPC server\n");
                k.failed = true;
                return false;
            }
        }
        k.loaded = true;
        slog("native sound driver running (NUSOUND2 recompiled, native SPU2 at 48 kHz; PS2X_NATIVE_SOUND=0 = emulated IOP)\n");
        return true;
    }

    float soundSpeed();

    // PS2X_PERF_LOG: one line every 5 s
    void perfReport()
    {
        static const bool on = envTrue("PS2X_PERF_LOG", false);
        if (!on)
            return;
        Kernel &k = K();
        static auto last = std::chrono::steady_clock::now();
        static uint64_t lastCalls = 0, lastNs = 0, lastReads = 0, lastBytes = 0, lastKon = 0;
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - last).count();
        if (secs < 5.0)
            return;
        last = now;
        const uint64_t calls = k.rpcCalls.load(), ns = k.rpcNanos.load(), reads = k.cdReads.load(), bytes = k.cdBytes.load();
        const uint64_t kon = haven_spu::spu().keyOns.load();
        const uint64_t dc = calls - lastCalls;
        slog("perf: rpc/s=%.1f us/rpc=%.1f key-ons/s=%.1f voices=%d cd_reads=+%llu (%.2f MB) timer_ticks=%llu speed=%.2f\n",
             dc / secs, dc ? (ns - lastNs) / 1000.0 / dc : 0.0, (kon - lastKon) / secs, haven_spu::spu().activeVoices(),
             static_cast<unsigned long long>(reads - lastReads), (bytes - lastBytes) / 1048576.0,
             static_cast<unsigned long long>(k.timerTicks.load()), soundSpeed());
        lastCalls = calls; lastNs = ns; lastReads = reads; lastBytes = bytes; lastKon = kon;
    }

    bool rpc(uint8_t *rdram, uint32_t fno, uint32_t sendAddr, uint32_t sendSize, uint32_t recvAddr, uint32_t recvSize)
    {
        Kernel &k = K();
        const auto t0 = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lk(k.cpu);
        tl_lock = &lk;
        k.eeRam = rdram;
        const uint32_t buf = k.rpcBuf & kIopMask;
        const uint32_t n = (std::min<uint32_t>)(sendSize, 4096u);
        const uint32_t sphys = sendAddr & 0x01FFFFFFu;
        if (n && sphys + n <= 0x02000000u)
            std::memcpy(IOP_RAM + buf, rdram + sphys, n);
        IopCpu c{};
        c.r[29] = kRpcStackTop;
        c.r[31] = 0;
        c.r[4] = fno;
        c.r[5] = k.rpcBuf;
        c.r[6] = sendSize;
        nus2::dispatch(c, k.rpcFunc);
        const uint32_t reply = c.r[2] & kIopMask;
        const uint32_t rphys = recvAddr & 0x01FFFFFFu;
        if (recvAddr && recvSize && rphys + recvSize <= 0x02000000u && reply + recvSize <= kIopRamBytes)
            std::memcpy(rdram + rphys, IOP_RAM + reply, recvSize);
        deliverPending();
        tl_lock = nullptr;
        lk.unlock();
        k.rpcCalls.fetch_add(1u, std::memory_order_relaxed);
        k.rpcNanos.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - t0).count()),
                             std::memory_order_relaxed);
        perfReport();
        return true;
    }

    int32_t masterVolumePercent()
    {
        static const int32_t v = []
        {
            const char *e = std::getenv("PS2X_SOUND_VOLUME");
            int p = e && *e ? std::atoi(e) : 100;
            return p < 0 ? 0 : (p > 400 ? 400 : p);
        }();
        return v;
    }
} // namespace haven_snd

extern "C" void havenFmvAudioEnsureHostStream(); // ps2_audio_stream.cpp (patch 34)
extern "C" float havenNativeSoundSpeed();

extern "C"
{
    bool havenNativeSoundEnabled()
    {
        static const bool on = haven_snd::envTrue("PS2X_NATIVE_SOUND", true);
        return on;
    }

    static bool havenNativeSoundNameIs(const char *path, const char *leaf)
    {
        if (!path)
            return false;
        std::string p(path);
        for (char &ch : p)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        const size_t sl = p.find_last_of("\\/:");
        std::string name = sl == std::string::npos ? p : p.substr(sl + 1);
        const size_t semi = name.find(';');
        if (semi != std::string::npos)
            name = name.substr(0, semi);
        return name == leaf;
    }

    // NUSOUND2.IRX: replaced by the recompiled driver.
    bool havenNativeSoundIsDriverIrx(const char *path)
    {
        return havenNativeSoundEnabled() && havenNativeSoundNameIs(path, "NUSOUND2.IRX");
    }

    // The disc's NUSOUND2.IRX is the one the driver was recompiled from (checked before LIBSD is skipped,
    // which is loaded first: if the native driver can't run, the emulated one needs LIBSD).
    static bool havenNativeSoundDriverMatches()
    {
        uint64_t size = 0;
        uint32_t lbn = 0, sectors = 0, idx = 0;
        if (!havenNativeDiscResolvePathC(nullptr, "SYS250/NUSOUND2.IRX", nullptr, 0, &size, &lbn, &sectors, &idx))
            return true; // can't check: trust it
        return size == haven_snd::kDriverIrxSize;
    }

    // LIBSD.IRX / SDRDRV.IRX: only needed by the emulated driver and the IOP movie-sound path.
    bool havenNativeSoundIsSpuIrx(const char *path)
    {
        return havenNativeSoundEnabled() && (havenNativeSoundNameIs(path, "LIBSD.IRX") || havenNativeSoundNameIs(path, "SDRDRV.IRX")) &&
               havenNativeSoundDriverMatches();
    }

    // Starts the native driver. Returns false when it can't (the caller loads the IRX on the emulated IOP).
    bool havenNativeSoundLoadDriver(const char *path)
    {
        uint64_t size = 0;
        uint32_t lbn = 0, sectors = 0, idx = 0;
        std::string p = path ? haven_snd::stripDevice(path) : std::string();
        if (!havenNativeDiscResolvePathC(nullptr, p.c_str(), nullptr, 0, &size, &lbn, &sectors, &idx))
            size = 0; // can't check the size: trust the recompiled driver
        const bool ok = haven_snd::loadDriver(size);
        if (ok)
            havenFmvAudioEnsureHostStream();
        return ok;
    }

    bool havenNativeSoundOwnsSid(uint32_t sid)
    {
        const haven_snd::Kernel &k = haven_snd::K();
        return k.loaded && sid == 0x12345u;
    }

    bool havenNativeSoundRpc(uint8_t *rdram, uint32_t sid, uint32_t fno, uint32_t sendAddr, uint32_t sendSize,
                             uint32_t recvAddr, uint32_t recvSize)
    {
        if (!havenNativeSoundOwnsSid(sid) || !rdram)
            return false;
        if (haven_snd::traceOn())
            haven_snd::slog("rpc fno=%u send=0x%x/%u recv=0x%x/%u\n", fno, sendAddr, sendSize, recvAddr, recvSize);
        return haven_snd::rpc(rdram, fno, sendAddr, sendSize, recvAddr, recvSize);
    }

    // ---- game-clock following (stopgap until slow scenes hold 60 fps)
    // Haven's cutscenes advance one step per game frame. When a heavy scene drops below 60 vblanks/s, sound on the PC's
    // clock would run ahead of the picture (speech out of sync). So the SPU's playback speed follows the game's own
    // vblank rate: 1.0 at 60, vps/60 below that. Stalls under 10 vps (loading) keep 1.0. PS2X_SOUND_FOLLOW_GAME=0 = off.
    static std::atomic<float> g_havenSoundSpeedTarget{1.0f};
    static std::atomic<float> g_havenSoundSpeedNow{1.0f};

    // Called once per host frame with the guest vblank counter (ps2_runtime.cpp UploadFrame).
    void havenNativeSoundNoteVsync(uint64_t tick)
    {
        static const bool follow = haven_snd::envTrue("PS2X_SOUND_FOLLOW_GAME", true);
        if (!follow)
            return;
        struct Sample { std::chrono::steady_clock::time_point t; uint64_t tick; };
        static std::deque<Sample> hist;
        const auto now = std::chrono::steady_clock::now();
        hist.push_back({now, tick});
        while (hist.size() > 2u && now - hist[1].t > std::chrono::milliseconds(500))
            hist.pop_front();
        const double span = std::chrono::duration<double>(now - hist.front().t).count();
        if (span < 0.25)
            return;
        const double vps = static_cast<double>(tick - hist.front().tick) / span;
        float speed = 1.0f;
        if (vps >= 10.0 && vps < 57.0)
            speed = static_cast<float>(vps / 60.0);
        g_havenSoundSpeedTarget.store(speed, std::memory_order_relaxed);
    }

    // Called from the host audio callback: adds the native SPU2 output.
    void havenNativeSoundMixInto(int16_t *out, size_t frames)
    {
        if (!haven_snd::K().loaded || !out || frames == 0u)
            return;
        // Source samples come from the SPU through a small FIFO; output position advances by `speed` source frames per
        // output frame (exact copy at 1.0, linear interpolation below).
        static std::vector<int16_t> fifo;  // stereo frames
        static size_t head = 0;            // first frame still needed
        static double pos = 0.0;           // fractional position past head
        float speed = g_havenSoundSpeedNow.load(std::memory_order_relaxed);
        const float target = g_havenSoundSpeedTarget.load(std::memory_order_relaxed);
        speed += (target - speed) * 0.2f;
        if (std::fabs(speed - target) < 0.002f)
            speed = target;
        g_havenSoundSpeedNow.store(speed, std::memory_order_relaxed);
        const int32_t vol = haven_snd::masterVolumePercent();
        constexpr size_t kChunk = 64u;
        for (size_t i = 0; i < frames; ++i)
        {
            const size_t idx = head + static_cast<size_t>(pos);
            while (idx + 1u >= fifo.size() / 2u)
            {
                const size_t at = fifo.size();
                fifo.resize(at + kChunk * 2u, 0);
                haven_spu::spu().render(fifo.data() + at, kChunk);
            }
            const double frac = pos - std::floor(pos);
            for (int ch = 0; ch < 2; ++ch)
            {
                const int32_t a = fifo[idx * 2u + ch], b = fifo[(idx + 1u) * 2u + ch];
                int32_t v = frac == 0.0 ? a : static_cast<int32_t>(std::lrint(a + (b - a) * frac));
                if (vol != 100)
                    v = v * vol / 100;
                out[i * 2u + ch] = haven_spu::clamp16(out[i * 2u + ch] + v);
            }
            pos += speed;
            const size_t whole = static_cast<size_t>(pos);
            head += whole;
            pos -= static_cast<double>(whole);
        }
        if (head > 4096u) // drop consumed frames
        {
            fifo.erase(fifo.begin(), fifo.begin() + static_cast<std::ptrdiff_t>(head * 2u));
            head = 0;
        }
    }

    float havenNativeSoundSpeed() { return g_havenSoundSpeedNow.load(std::memory_order_relaxed); }

    // For the PS2X_PERF_LOG line.
    void havenNativeSoundGetStats(uint64_t *rpcCalls, uint64_t *rpcNanos, uint64_t *cdReads, uint64_t *timerTicks,
                                  uint64_t *keyOns, uint64_t *renderedFrames)
    {
        haven_snd::Kernel &k = haven_snd::K();
        if (rpcCalls) *rpcCalls = k.rpcCalls.load(std::memory_order_relaxed);
        if (rpcNanos) *rpcNanos = k.rpcNanos.load(std::memory_order_relaxed);
        if (cdReads) *cdReads = k.cdReads.load(std::memory_order_relaxed);
        if (timerTicks) *timerTicks = k.timerTicks.load(std::memory_order_relaxed);
        if (keyOns) *keyOns = haven_spu::spu().keyOns.load(std::memory_order_relaxed);
        if (renderedFrames) *renderedFrames = haven_spu::spu().renderedFrames.load(std::memory_order_relaxed);
    }
}

namespace haven_snd
{
    float soundSpeed() { return ::havenNativeSoundSpeed(); }
}
