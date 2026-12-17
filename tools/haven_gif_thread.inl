// haven-local: GIF packets are parsed by the GS frontend on their own thread ("GIF worker"), so the EE
// thread (game code + VU1) no longer spends ~half of every VU1 run's host time in GS::processGIFPacket
// (GIF tag parsing, register writes, building primitive batches). Included at the end of ps2_gif_arbiter.cpp.
//
// GifArbiter::drain() hands its sorted packets to the worker instead of processing them inline. Packet
// order is unchanged (one FIFO, in drain order). Anything that reads or changes GS state from another thread
// first waits until every packet queued so far has been processed (havenGifSync): GS privileged register
// accesses (CSR/SIGLBLID/DISPFB...), the GS frontend's public entry points (register writes from the
// libgraph stubs, local->host reads, VRAM access, reset) - see apply_runtime_patches.py patch 27.
// PS2X_GIF_THREAD=0 turns it off (everything inline as before).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

bool havenVu1IsWorker(); // haven-local (haven_vu1_thread.inl, in ps2_memory.cpp)

namespace
{
    struct HavenGifChunk
    {
        std::vector<uint8_t> data;
        std::vector<uint32_t> sizes;
    };

    struct HavenGifWorker
    {
        std::mutex m;
        std::condition_variable cvWork, cvDone;
        std::deque<HavenGifChunk> q;
        std::vector<HavenGifChunk> freeChunks;
        uint64_t qBytes = 0;
        uint64_t pushed = 0, done = 0;
        GifArbiter::ProcessPacketFn fn;
        bool started = false;
        // stats (PS2X_PERF_LOG)
        std::atomic<uint64_t> busyNs{0}, syncNs{0}, syncs{0}, fullNs{0}, packets{0}, bytes{0};
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    };
    HavenGifWorker &havenGifWorker()
    {
        static HavenGifWorker *w = new HavenGifWorker(); // never destroyed: the worker thread outlives main()
        return *w;
    }
    thread_local bool t_havenGifIsWorker = false;
    thread_local HavenGifChunk t_havenGifLocalChunk;
    thread_local GifArbiter::ProcessPacketFn t_havenGifLocalFn;

    uint64_t havenNsSince(std::chrono::steady_clock::time_point t0)
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }

    void havenGifStats(HavenGifWorker &w)
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        if (!on)
            return;
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - w.since).count();
        if (secs < 5.0)
            return;
        w.since = std::chrono::steady_clock::now();
        std::fprintf(stderr, "[haven-gifq] GIF worker: %.0f packets/s (%.1f MB/s), worker busy %.0f ms/s | EE waits: sync %.0f ms/s (%.0f/s), queue full %.0f ms/s\n",
                     w.packets.exchange(0) / secs, w.bytes.exchange(0) / secs / 1048576.0, w.busyNs.exchange(0) / 1e6 / secs,
                     w.syncNs.exchange(0) / 1e6 / secs, w.syncs.exchange(0) / secs, w.fullNs.exchange(0) / 1e6 / secs);
    }

    void havenGifWorkerLoop()
    {
        t_havenGifIsWorker = true;
        HavenGifWorker &w = havenGifWorker();
        std::deque<HavenGifChunk> batch;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(w.m);
                w.cvWork.wait(lock, [&]() { return !w.q.empty(); });
                batch.swap(w.q);
            }
            const auto t0 = std::chrono::steady_clock::now();
            uint64_t n = 0, bytes = 0;
            for (HavenGifChunk &ch : batch)
            {
                const uint8_t *base = ch.data.data();
                size_t off = 0;
                for (uint32_t sz : ch.sizes)
                {
                    if (sz)
                        w.fn(base + off, sz);
                    off += sz;
                }
                bytes += ch.data.size();
                n += ch.sizes.size();
                ch.data.clear();
                ch.sizes.clear();
            }
            w.busyNs += havenNsSince(t0);
            w.packets += n;
            w.bytes += bytes;
            {
                std::lock_guard<std::mutex> lock(w.m);
                w.done += n;
                w.qBytes -= bytes;
                for (HavenGifChunk &ch : batch)
                {
                    if (w.freeChunks.size() < 16u && ch.data.capacity() <= (1u << 20))
                        w.freeChunks.push_back(std::move(ch));
                }
            }
            batch.clear();
            w.cvDone.notify_all();
        }
    }

    void havenGifFlushChunk(HavenGifChunk &ch, const GifArbiter::ProcessPacketFn &fn)
    {
        if (ch.sizes.empty())
            return;
        HavenGifWorker &w = havenGifWorker();
        bool wasEmpty = false;
        {
            std::unique_lock<std::mutex> lock(w.m);
            if (!w.started)
            {
                w.fn = fn;
                w.started = true;
                std::thread(havenGifWorkerLoop).detach();
                std::fprintf(stderr, "[haven-gifq] GIF packets are processed on their own thread (PS2X_GIF_THREAD=0 to turn off)\n");
            }
            // Keep at most ~2 frames of GIF data in flight (a busy frame is ~10-20 MB).
            if (w.qBytes > (48u << 20) || w.pushed - w.done > 200000u)
            {
                const auto t0 = std::chrono::steady_clock::now();
                w.cvDone.wait(lock, [&]() { return w.qBytes <= (16u << 20) && w.pushed - w.done <= 50000u; });
                w.fullNs += havenNsSince(t0);
            }
            wasEmpty = w.q.empty();
            w.qBytes += ch.data.size();
            w.pushed += ch.sizes.size();
            w.q.push_back(std::move(ch));
            if (!w.freeChunks.empty())
            {
                ch = std::move(w.freeChunks.back());
                w.freeChunks.pop_back();
            }
            else
            {
                ch.data.clear();
                ch.sizes.clear();
            }
        }
        if (wasEmpty)
            w.cvWork.notify_one();
        havenGifStats(w);
    }
}

bool havenGifThreaded()
{
    static const bool on = []() { const char *v = std::getenv("PS2X_GIF_THREAD"); return !(v && v[0] == '0'); }();
    return on;
}

bool havenGifIsWorker() { return t_havenGifIsWorker; }

void havenGifFlushLocal()
{
    if (!t_havenGifLocalChunk.sizes.empty() && t_havenGifLocalFn)
        havenGifFlushChunk(t_havenGifLocalChunk, t_havenGifLocalFn);
}

// Waits until every packet queued so far has reached the GS frontend. No-op on the worker itself.
void havenVu1Sync(int why); // haven-local (haven_vu1_thread.inl, in ps2_memory.cpp)
void havenGifSync()
{
    if (!t_havenGifIsWorker)
        havenVu1Sync(0); // VIF1/VU1 jobs queued so far produce GIF packets first (no-op on the VU1 worker)
    if (!havenGifThreaded() || t_havenGifIsWorker)
        return;
    havenGifFlushLocal();
    HavenGifWorker &w = havenGifWorker();
    std::unique_lock<std::mutex> lock(w.m);
    if (w.done == w.pushed)
        return;
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t target = w.pushed;
    w.cvDone.wait(lock, [&]() { return w.done >= target; });
    w.syncNs += havenNsSince(t0);
    ++w.syncs;
}

namespace
{
    void havenGifPushDirect(const GifArbiter::ProcessPacketFn &fn, const uint8_t *data, uint32_t sizeBytes)
    {
        if (!t_havenGifLocalFn)
            t_havenGifLocalFn = fn;
        if (t_havenGifLocalChunk.data.capacity() == 0u)
        {
            t_havenGifLocalChunk.data.reserve(131072u);
            t_havenGifLocalChunk.sizes.reserve(128u);
        }
        const size_t oldSz = t_havenGifLocalChunk.data.size();
        t_havenGifLocalChunk.data.resize(oldSz + sizeBytes);
        std::memcpy(t_havenGifLocalChunk.data.data() + oldSz, data, sizeBytes);
        t_havenGifLocalChunk.sizes.push_back(sizeBytes);
        if (!havenVu1IsWorker() || t_havenGifLocalChunk.sizes.size() >= 128u || t_havenGifLocalChunk.data.size() >= 131072u)
            havenGifFlushChunk(t_havenGifLocalChunk, fn);
    }

    void havenGifPush(const GifArbiter::ProcessPacketFn &fn, std::vector<GifArbiterPacket> &packets)
    {
        if (packets.empty())
            return;
        if (!t_havenGifLocalFn)
            t_havenGifLocalFn = fn;
        for (GifArbiterPacket &pkt : packets)
        {
            if (pkt.data.empty())
                continue;
            const size_t oldSz = t_havenGifLocalChunk.data.size();
            t_havenGifLocalChunk.data.resize(oldSz + pkt.data.size());
            std::memcpy(t_havenGifLocalChunk.data.data() + oldSz, pkt.data.data(), pkt.data.size());
            t_havenGifLocalChunk.sizes.push_back(static_cast<uint32_t>(pkt.data.size()));
        }
        if (!havenVu1IsWorker() || t_havenGifLocalChunk.sizes.size() >= 128u || t_havenGifLocalChunk.data.size() >= 131072u)
            havenGifFlushChunk(t_havenGifLocalChunk, fn);
    }
}
