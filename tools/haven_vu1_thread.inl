// haven-local: VIF1 + VU1 on their own thread ("VU1 worker"). Included near the top of ps2_memory.cpp.
//
// On a real PS2 the VIF1 DMA channel, VIF1 and VU1 run alongside the EE: the game kicks a DMA chain full of
// UNPACK/MSCAL commands and goes on with its own work while VU1 transforms and draws. The runtime used to do
// all of it inside the DMA kick on the EE thread - in busy scenes that is 60-75% of the EE thread's time.
//
// processPendingTransfers() now copies each VIF1 and GIF (PATH3) transfer (the chain data is already a copy) into a job and
// hands it to the worker, which runs processVIF1Data() (VIF1 commands, VU1 programs, XGKICK/DIRECT into the
// GIF arbiter) and drains the arbiter (packets go on to the GIF worker, haven_gif_thread.inl). Jobs run in
// kick order. The DMA channel is reported finished at once, as before; its data was copied, so the game may
// reuse its buffers.
//
// Anything else that touches state the worker owns first waits until every job queued so far is done
// (havenVu1Sync): VU1/VU0 memory accesses from the EE, VIF1 register writes and the VIF1 FIFO, any other GIF
// arbiter use from the EE and everything that waits for the GIF worker (havenGifSync: GS privileged registers,
// GS frontend entry points, the libgraph display/swap/vsync stubs).
// PS2X_VU1_THREAD=0 turns it off (everything inline as before).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

void havenGifFlushLocal(); // haven-local (haven_gif_thread.inl, in ps2_gif_arbiter.cpp)

namespace
{
    enum HavenVu1SyncWhy
    {
        kHavenVu1SyncGs,       // havenGifSync (GS registers, GS frontend, vsync)
        kHavenVu1SyncVuMem,    // EE read/write of VU memory
        kHavenVu1SyncVifReg,   // VIF1 register write
        kHavenVu1SyncVifFifo,  // VIF1 FIFO write
        kHavenVu1SyncGif,      // GIF arbiter use from the EE (PATH3)
        kHavenVu1SyncGifStat,  // unused (GIF_STAT reads don't wait)
        kHavenVu1SyncDma,      // unused
        kHavenVu1SyncFull,     // queue full
        kHavenVu1SyncWhyCount
    };
    const char *const kHavenVu1SyncNames[kHavenVu1SyncWhyCount] = {"gs", "vu-mem", "vif-reg", "vif-fifo", "gif", "gif-stat", "dma", "full"};

    // kind 0: VIF1 DMA data, kind 1: GIF (PATH3) DMA data - both in kick order
    struct HavenVu1Job
    {
        int kind = 0;
        std::vector<uint8_t> data;
    };

    struct HavenVu1Worker
    {
        std::mutex m;
        std::condition_variable cvWork, cvDone;
        std::deque<HavenVu1Job> q;
        std::vector<std::vector<uint8_t>> freeBuffers; // used job buffers, handed back to the EE thread
        uint64_t qBytes = 0;
        uint64_t pushed = 0, done = 0;
        std::function<void(int, const uint8_t *, uint32_t)> fn;
        bool started = false;
        std::atomic<uint64_t> busyNs{0}, jobs{0}, bytes{0};
        std::atomic<uint64_t> busyTotalNs{0}, waitTotalNs{0}; // never reset (late-frame log)
        std::atomic<uint64_t> waitNs[kHavenVu1SyncWhyCount]{}, waits[kHavenVu1SyncWhyCount]{};
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };
    HavenVu1Worker &havenVu1Worker()
    {
        static HavenVu1Worker *w = new HavenVu1Worker(); // never destroyed: the worker thread outlives main()
        return *w;
    }
    thread_local bool t_havenVu1IsWorker = false;

    uint64_t havenVu1NsSince(std::chrono::steady_clock::time_point t0)
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }

    void havenVu1Stats(HavenVu1Worker &w)
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        if (!on)
            return;
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - w.since).count();
        if (secs < 5.0)
            return;
        w.since = std::chrono::steady_clock::now();
        char waitsText[512];
        int n = 0;
        double total = 0.0;
        waitsText[0] = 0;
        for (int i = 0; i < kHavenVu1SyncWhyCount; ++i)
        {
            const double ms = w.waitNs[i].exchange(0) / 1e6 / secs;
            const double cnt = w.waits[i].exchange(0) / secs;
            total += ms;
            if (cnt >= 0.5 && n < 400)
                n += std::snprintf(waitsText + n, sizeof(waitsText) - n, " %s %.0fms/s (%.0f/s)", kHavenVu1SyncNames[i], ms, cnt);
        }
        std::fprintf(stderr, "[haven-vu1q] VU1 worker: %.0f jobs/s (%.1f MB/s), busy %.0f ms/s | EE waited %.0f ms/s:%s\n",
                     w.jobs.exchange(0) / secs, w.bytes.exchange(0) / secs / 1048576.0, w.busyNs.exchange(0) / 1e6 / secs,
                     total, waitsText);
    }

    // One line per late frame (PS2X_PERF_LOG, at most 400): the 5 s averages hide short drops. Called by the EE thread
    // when it hands over a frame's VIF1 chain, which the game does once per frame.
    void havenVu1LateFrame(HavenVu1Worker &w, size_t chainBytes)
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        if (!on || chainBytes < 65536u)
            return;
        static auto last = std::chrono::steady_clock::now();
        static uint64_t lastBusy = 0, lastWait = 0, frames = 0;
        static int logged = 0;
        const double ms = havenVu1NsSince(last) / 1e6;
        last = std::chrono::steady_clock::now();
        const uint64_t busy = w.busyTotalNs.load(), wait = w.waitTotalNs.load();
        ++frames;
        if (ms > 25.0 && ms < 1000.0 && logged < 400)
        {
            ++logged;
            std::fprintf(stderr, "[haven-late] frame %llu took %.1f ms: VU1 worker busy %.1f ms, EE waited for it %.1f ms, chain %.1f MB\n",
                         static_cast<unsigned long long>(frames), ms, (busy - lastBusy) / 1e6, (wait - lastWait) / 1e6, chainBytes / 1048576.0);
        }
        lastBusy = busy;
        lastWait = wait;
    }

    void havenVu1WorkerLoop()
    {
        t_havenVu1IsWorker = true;
        HavenVu1Worker &w = havenVu1Worker();
        std::deque<HavenVu1Job> batch;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(w.m);
                w.cvWork.wait(lock, [&]() { return !w.q.empty(); });
                batch.swap(w.q);
            }
            for (HavenVu1Job &job : batch)
            {
                const auto t0 = std::chrono::steady_clock::now();
                if (!job.data.empty())
                    w.fn(job.kind, job.data.data(), static_cast<uint32_t>(job.data.size()));
                havenGifFlushLocal(); // haven-local: flush batched GIF chunk before marking job done
                const uint64_t took = havenVu1NsSince(t0);
                w.busyNs += took;
                w.busyTotalNs += took;
                w.bytes += job.data.size();
                ++w.jobs;
                {
                    std::lock_guard<std::mutex> lock(w.m);
                    ++w.done; // one by one: a sync waits only for the jobs before it
                    w.qBytes -= job.data.size();
                    if (job.data.capacity() >= (256u << 10) && w.freeBuffers.size() < 4u)
                    {
                        job.data.clear();
                        w.freeBuffers.push_back(std::move(job.data));
                    }
                }
                w.cvDone.notify_all();
            }
            batch.clear();
        }
    }
}

// An empty buffer for a VIF1 chain. A busy frame's chain is 3-5 MB; growing a new vector to that size every frame
// (copies + fresh pages from the system) cost the EE thread ~8% of its time.
static std::vector<uint8_t> havenVu1TakeBuffer()
{
    HavenVu1Worker &w = havenVu1Worker();
    std::lock_guard<std::mutex> lock(w.m);
    std::vector<uint8_t> b;
    if (!w.freeBuffers.empty())
    {
        b = std::move(w.freeBuffers.back());
        w.freeBuffers.pop_back();
    }
    return b;
}

bool havenVu1Threaded()
{
    static const bool on = []() { const char *v = std::getenv("PS2X_VU1_THREAD"); return !(v && v[0] == '0'); }();
    return on;
}

bool havenVu1IsWorker() { return t_havenVu1IsWorker; }

// Waits until every VIF1 job queued so far has run. No-op on the worker itself.
void havenVu1Sync(int why)
{
    if (t_havenVu1IsWorker || !havenVu1Threaded())
        return;
    HavenVu1Worker &w = havenVu1Worker();
    std::unique_lock<std::mutex> lock(w.m);
    if (w.done == w.pushed)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t target = w.pushed;
    w.cvDone.wait(lock, [&]() { return w.done >= target; });
    if (why < 0 || why >= kHavenVu1SyncWhyCount)
        why = kHavenVu1SyncGs;
    const uint64_t waited = havenVu1NsSince(t0);
    w.waitNs[why] += waited;
    w.waitTotalNs += waited;
    ++w.waits[why];
}

namespace
{
    void havenVu1Push(const std::function<void(int, const uint8_t *, uint32_t)> &fn, int kind, std::vector<uint8_t> &&data)
    {
        HavenVu1Worker &w = havenVu1Worker();
        havenVu1LateFrame(w, data.size());
        {
            std::unique_lock<std::mutex> lock(w.m);
            if (!w.started)
            {
                w.fn = fn;
                w.started = true;
                std::thread(havenVu1WorkerLoop).detach();
                std::fprintf(stderr, "[haven-vu1q] VIF1/VU1 run on their own thread (PS2X_VU1_THREAD=0 to turn off)\n");
            }
            // At most ~one busy frame of VIF1 data in flight.
            if (w.qBytes > (32u << 20) || w.pushed - w.done > 4096u)
            {
                const auto t0 = std::chrono::steady_clock::now();
                w.cvDone.wait(lock, [&]() { return w.qBytes <= (8u << 20) && w.pushed - w.done <= 1024u; });
                w.waitNs[kHavenVu1SyncFull] += havenVu1NsSince(t0);
                ++w.waits[kHavenVu1SyncFull];
            }
            w.qBytes += data.size();
            ++w.pushed;
            w.q.push_back(HavenVu1Job{kind, std::move(data)});
        }
        w.cvWork.notify_one();
        havenVu1Stats(w);
    }
}
