// haven-local (tools/haven_fmv_audio.inl, inserted into ps2_audio_stream.cpp by
// apply_runtime_patches.py 34): Native PC movie audio for Haven's PSS streams.
//
// Haven's movies (INTRO_30.PSS, VID_NTSC.PSS) mux 48 kHz 16-bit LE stereo PCM in
// MPEG-2 private_stream_1 (0xBD) PES packets:
//   - 4-byte PS2 sub-stream header (`ff a0 xx xx`)
//   - 40-byte Sony ADS/SShd+SSbd header on the first packet (`SShd` + 24-byte fmt + `SSbd` + dataSize)
//   - Continuous 1024-byte blocks (512 bytes Left int16_t LE, 512 bytes Right int16_t LE).
//
// Previously this went EE -> SIF DMA -> IOP SDRDRV.IRX -> SPU2 AutoDMA -> host audio,
// burning IOP emulation time and fighting IOP/EE clock sync. Here we demux the PCM
// straight from MPEG.cpp into a lock-free host ring mixed in fillHostAudio(), track
// presentation timing against video frames, and answer ezmpeg's sceSdRemote calls
// natively with zero IOP involvement.
//
// Fallback: PS2X_FMV_AUDIO=iop reverts to the old SDRDRV.IRX IOP path.

#include <chrono>
#include <mutex>

namespace
{
    constexpr size_t kHavenFmvRingFrames = 1u << 19u; // 524,288 stereo frames (~10.9 s @ 48 kHz)
    constexpr size_t kHavenFmvRingMask = kHavenFmvRingFrames - 1u;
    constexpr uint32_t kHavenFmvSampleRate = 48000u;

    struct HavenFmvAudioState
    {
        // Lock-free SPSC PCM ring (producer: MPEG.cpp demux thread, consumer: host audio callback)
        std::vector<int16_t> samples = std::vector<int16_t>(kHavenFmvRingFrames * 2u, 0);
        std::atomic<uint64_t> writeFrames{0u}; // monotonic total frames written since reset
        std::atomic<uint64_t> readFrames{0u};  // monotonic total frames consumed since reset
        std::atomic<uint32_t> resetEpoch{0u};  // incremented on reset so consumer drops stale phase

        // Playback controls (set by native sceSdRemote, read by audio callback)
        std::atomic<bool> playing{false};
        std::atomic<int32_t> volL{0x3FFF};
        std::atomic<int32_t> volR{0x3FFF};
        std::atomic<uint64_t> playedSinceStart{0u};
        std::atomic<uint64_t> hostCallbackCount{0u};
        std::atomic<uint64_t> underruns{0u};
        std::atomic<uint64_t> syncDrops{0u};
        std::atomic<uint64_t> syncHolds{0u};
        std::atomic<uint64_t> droppedOverflowFrames{0u};

        // Video presentation target (in audio frames since movie start) for PTS / lip-sync
        std::atomic<int64_t> videoTargetAudioFrame{-1};
        std::atomic<uint32_t> videoFramesPresented{0u};

        // Audio callback local state (only touched by audio callback thread)
        uint32_t cbEpoch = 0u;
        double cbFrac = 0.0;

        // Producer-side PSS/SShd/SSbd parser & BlockTrans state (guarded by parserMutex)
        std::mutex parserMutex;
        bool headerParsed = false;
        uint32_t sampleRate = kHavenFmvSampleRate;
        uint32_t channels = 2u;
        uint32_t interleave = 512u;
        uint64_t dataBytesLimit = 0u; // 0 = unlimited (if no SSbd header found)
        uint64_t dataBytesConsumed = 0u;
        int64_t firstAudioPts90k = -1;
        int64_t firstVideoPts90k = -1;
        std::vector<uint8_t> pendingBytes;

        // Virtual IOP BlockTrans state (for ezmpeg's audioDecSendToIOP / Pause / Resume)
        uint32_t iopBufBase = 0u;
        uint32_t iopBufSize = 0u;
        uint32_t iopStartOffset = 0u;
        uint32_t iopPausedOffset = 0u;
        bool blockActive = false;
        bool blockLoop = true;
        std::chrono::steady_clock::time_point blockStartTime{};

        // Diagnostics
        uint64_t totalPssPackets = 0u;
        uint64_t totalPcmBytesIn = 0u;
        uint64_t totalFramesDecoded = 0u;
        int16_t peakAbsSample = 0;

        static uint32_t readLe32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) |
                   (static_cast<uint32_t>(p[3]) << 24u);
        }

        static int16_t readLe16(const uint8_t *p)
        {
            return static_cast<int16_t>(
                static_cast<uint16_t>(p[0]) |
                (static_cast<uint16_t>(p[1]) << 8u));
        }

        static int16_t clamp16(int32_t v)
        {
            if (v > 32767)
                return 32767;
            if (v < -32768)
                return -32768;
            return static_cast<int16_t>(v);
        }

        void pushStereoFrames(const int16_t *interleaved, size_t count)
        {
            if (count == 0u)
                return;
            const uint64_t w = writeFrames.load(std::memory_order_relaxed);
            const uint64_t r = readFrames.load(std::memory_order_acquire);
            const uint64_t used = (w >= r) ? (w - r) : 0u;
            const uint64_t free = (used < kHavenFmvRingFrames) ? (kHavenFmvRingFrames - used) : 0u;
            const size_t toWrite = static_cast<size_t>(std::min<uint64_t>(count, free));
            if (toWrite < count)
            {
                droppedOverflowFrames.fetch_add(count - toWrite, std::memory_order_relaxed);
            }
            for (size_t i = 0u; i < toWrite; ++i)
            {
                const size_t slot = static_cast<size_t>((w + i) & kHavenFmvRingMask);
                const int16_t l = interleaved[i * 2u + 0u];
                const int16_t rS = interleaved[i * 2u + 1u];
                samples[slot * 2u + 0u] = l;
                samples[slot * 2u + 1u] = rS;
                const int32_t absL = (l < 0) ? -static_cast<int32_t>(l) : static_cast<int32_t>(l);
                const int32_t absR = (rS < 0) ? -static_cast<int32_t>(rS) : static_cast<int32_t>(rS);
                const int32_t mx = (absL > absR) ? absL : absR;
                if (mx > peakAbsSample)
                    peakAbsSample = static_cast<int16_t>(mx > 32767 ? 32767 : mx);
            }
            writeFrames.store(w + toWrite, std::memory_order_release);
            totalFramesDecoded += toWrite;
        }

        void drainPendingBlocksLocked()
        {
            // Try parsing the 40-byte Sony ADS header ("SShd" ... "SSbd") at stream start.
            if (!headerParsed)
            {
                if (pendingBytes.size() < 40u)
                    return;
                if (std::memcmp(pendingBytes.data(), "SShd", 4) == 0)
                {
                    const uint32_t hdrSize = readLe32(pendingBytes.data() + 4u);
                    const uint32_t ssbdOff = 8u + hdrSize;
                    if (pendingBytes.size() < ssbdOff + 8u)
                        return;
                    // type = readLe32(data + 8) (1 = 16-bit LE PCM)
                    const uint32_t sr = readLe32(pendingBytes.data() + 12u);
                    const uint32_t ch = readLe32(pendingBytes.data() + 16u);
                    const uint32_t il = readLe32(pendingBytes.data() + 20u);
                    sampleRate = (sr >= 8000u && sr <= 96000u) ? sr : kHavenFmvSampleRate;
                    channels = (ch == 1u || ch == 2u) ? ch : 2u;
                    interleave = (il >= 2u && (il & 1u) == 0u && il <= 16384u) ? il : 512u;
                    if (std::memcmp(pendingBytes.data() + ssbdOff, "SSbd", 4) == 0)
                    {
                        dataBytesLimit = readLe32(pendingBytes.data() + ssbdOff + 4u);
                    }
                    else
                    {
                        dataBytesLimit = 0u;
                    }
                    pendingBytes.erase(pendingBytes.begin(), pendingBytes.begin() + ssbdOff + 8u);
                    headerParsed = true;
                    if (std::getenv("PS2X_PERF_LOG") != nullptr)
                    {
                        std::fprintf(stderr,
                                     "[haven-fmv-audio] SShd parsed: %u Hz, %u ch, interleave=%u, dataBytes=%llu\n",
                                     sampleRate, channels, interleave,
                                     static_cast<unsigned long long>(dataBytesLimit));
                    }
                }
                else
                {
                    // Headerless raw PCM fallback
                    headerParsed = true;
                    sampleRate = kHavenFmvSampleRate;
                    channels = 2u;
                    interleave = 512u;
                    dataBytesLimit = 0u;
                }
            }

            const size_t blockBytes = static_cast<size_t>(interleave) * static_cast<size_t>(channels);
            const size_t framesPerBlock = static_cast<size_t>(interleave) / 2u;
            if (blockBytes == 0u || framesPerBlock == 0u)
                return;

            std::vector<int16_t> blockOut(framesPerBlock * 2u);
            size_t consumed = 0u;
            while (pendingBytes.size() - consumed >= blockBytes)
            {
                if (dataBytesLimit != 0u && dataBytesConsumed >= dataBytesLimit)
                {
                    consumed = pendingBytes.size();
                    break;
                }
                const uint8_t *blk = pendingBytes.data() + consumed;
                size_t validFrames = framesPerBlock;
                if (dataBytesLimit != 0u)
                {
                    const uint64_t remBytes = dataBytesLimit - dataBytesConsumed;
                    if (remBytes < blockBytes)
                    {
                        validFrames = static_cast<size_t>(remBytes / (2u * channels));
                    }
                }
                if (channels == 2u)
                {
                    const uint8_t *leftPtr = blk;
                    const uint8_t *rightPtr = blk + interleave;
                    for (size_t f = 0u; f < validFrames; ++f)
                    {
                        blockOut[f * 2u + 0u] = readLe16(leftPtr + f * 2u);
                        blockOut[f * 2u + 1u] = readLe16(rightPtr + f * 2u);
                    }
                }
                else
                {
                    for (size_t f = 0u; f < validFrames; ++f)
                    {
                        const int16_t s = readLe16(blk + f * 2u);
                        blockOut[f * 2u + 0u] = s;
                        blockOut[f * 2u + 1u] = s;
                    }
                }
                pushStereoFrames(blockOut.data(), validFrames);
                consumed += blockBytes;
                dataBytesConsumed += blockBytes;
            }
            if (consumed > 0u)
            {
                pendingBytes.erase(pendingBytes.begin(), pendingBytes.begin() + consumed);
            }
        }

        uint32_t currentVirtualIopStatusLocked() const
        {
            if (iopBufSize == 0u)
                return iopBufBase & 0x00FFFFFFu;
            uint64_t playedFrames = 0u;
            if (blockActive)
            {
                if (hostCallbackCount.load(std::memory_order_relaxed) > 0u)
                {
                    playedFrames = playedSinceStart.load(std::memory_order_acquire);
                }
                else
                {
                    // Headless / no audio device fallback: pace virtual IOP pointer at 48 kHz wall clock.
                    const auto now = std::chrono::steady_clock::now();
                    const double elapsedSec = std::chrono::duration<double>(now - blockStartTime).count();
                    if (elapsedSec > 0.0)
                        playedFrames = static_cast<uint64_t>(elapsedSec * static_cast<double>(kHavenFmvSampleRate));
                }
            }
            const uint64_t playedBytes = playedFrames * 4u;
            const uint32_t offset = blockActive
                                        ? static_cast<uint32_t>((static_cast<uint64_t>(iopStartOffset) + playedBytes) % iopBufSize)
                                        : (iopPausedOffset % iopBufSize);
            const uint32_t pos = (iopBufBase + offset) & 0x00FFFFFFu;
            const uint32_t halfSize = iopBufSize / 2u;
            const uint32_t bank = (blockLoop && halfSize != 0u && offset >= halfSize) ? 1u : 0u;
            return (bank << 24u) | pos;
        }
    };

    HavenFmvAudioState &havenFmvAudio()
    {
        static HavenFmvAudioState s_state;
        return s_state;
    }

    // Active Spu2AudioOutput so native FMV audio can ensure the host stream is open
    // even before SPU2 submits its first frame.
    std::atomic<Spu2AudioOutput *> g_havenActiveAudioOutput{nullptr};
} // namespace

extern "C" {

bool havenFmvAudioEnabled()
{
    static const bool s_enabled = []()
    {
        const char *e = std::getenv("PS2X_FMV_AUDIO");
        if (e && (std::strcmp(e, "iop") == 0 || std::strcmp(e, "IOP") == 0 || std::strcmp(e, "0") == 0))
            return false;
        return true;
    }();
    return s_enabled;
}

void havenFmvAudioEnsureHostStream()
{
    if (Spu2AudioOutput *out = g_havenActiveAudioOutput.load(std::memory_order_acquire))
    {
        out->submit(nullptr, 0u);
    }
}

void havenFmvAudioReset()
{
    HavenFmvAudioState &st = havenFmvAudio();
    std::lock_guard<std::mutex> lock(st.parserMutex);
    st.playing.store(false, std::memory_order_release);
    st.resetEpoch.fetch_add(1u, std::memory_order_acq_rel);
    st.writeFrames.store(0u, std::memory_order_release);
    st.readFrames.store(0u, std::memory_order_release);
    st.playedSinceStart.store(0u, std::memory_order_release);
    st.videoTargetAudioFrame.store(-1, std::memory_order_release);
    st.videoFramesPresented.store(0u, std::memory_order_release);
    st.headerParsed = false;
    st.sampleRate = kHavenFmvSampleRate;
    st.channels = 2u;
    st.interleave = 512u;
    st.dataBytesLimit = 0u;
    st.dataBytesConsumed = 0u;
    st.firstAudioPts90k = -1;
    st.firstVideoPts90k = -1;
    st.pendingBytes.clear();
    st.blockActive = false;
    st.iopPausedOffset = 0u;
    st.totalPssPackets = 0u;
    st.totalPcmBytesIn = 0u;
    st.totalFramesDecoded = 0u;
    st.peakAbsSample = 0;
}

void havenFmvAudioPushPssPacket(const uint8_t *payload, size_t size, int64_t pts90k)
{
    if (!havenFmvAudioEnabled() || !payload || size == 0u)
        return;

    // Strip the 4-byte PS2 PSS private_stream_1 audio sub-stream header (ff a0 xx xx).
    if (size >= 4u && payload[0] == 0xFFu && (payload[1] & 0xF0u) == 0xA0u)
    {
        payload += 4u;
        size -= 4u;
    }
    if (size == 0u)
        return;

    HavenFmvAudioState &st = havenFmvAudio();
    std::lock_guard<std::mutex> lock(st.parserMutex);
    if (st.firstAudioPts90k < 0 && pts90k >= 0)
        st.firstAudioPts90k = pts90k;
    st.totalPssPackets += 1u;
    st.totalPcmBytesIn += size;
    st.pendingBytes.insert(st.pendingBytes.end(), payload, payload + size);
    st.drainPendingBlocksLocked();
}

void havenFmvAudioOnVideoFrame(uint32_t frameCount, int64_t pts90k)
{
    if (!havenFmvAudioEnabled())
        return;

    HavenFmvAudioState &st = havenFmvAudio();
    int64_t targetAudioFrame = -1;
    {
        std::lock_guard<std::mutex> lock(st.parserMutex);
        if (st.firstVideoPts90k < 0 && pts90k >= 0)
            st.firstVideoPts90k = pts90k;

        if (pts90k >= 0 && st.firstAudioPts90k >= 0 && pts90k >= st.firstAudioPts90k)
        {
            const int64_t delta90k = pts90k - st.firstAudioPts90k;
            targetAudioFrame = (delta90k * static_cast<int64_t>(st.sampleRate)) / 90000;
        }
        else if (pts90k >= 0 && st.firstVideoPts90k >= 0 && pts90k >= st.firstVideoPts90k)
        {
            const int64_t delta90k = pts90k - st.firstVideoPts90k;
            targetAudioFrame = (delta90k * static_cast<int64_t>(st.sampleRate)) / 90000;
        }
        else
        {
            // Fallback to NTSC 29.97 fps (30000/1001) pacing.
            targetAudioFrame = static_cast<int64_t>(
                (static_cast<uint64_t>(frameCount) * static_cast<uint64_t>(st.sampleRate) * 1001u) / 30000u);
        }
    }
    st.videoFramesPresented.store(frameCount + 1u, std::memory_order_release);
    st.videoTargetAudioFrame.store(targetAudioFrame, std::memory_order_release);
}

void havenFmvAudioSetParam(uint32_t reg, uint32_t val)
{
    HavenFmvAudioState &st = havenFmvAudio();
    const int32_t signedVol = static_cast<int16_t>(val & 0xFFFFu);
    if (reg == 0x0F80u || reg == 0x0F81u) // SD_P_BVOLL
    {
        st.volL.store(signedVol, std::memory_order_relaxed);
    }
    else if (reg == 0x1080u || reg == 0x1081u) // SD_P_BVOLR
    {
        st.volR.store(signedVol, std::memory_order_relaxed);
    }
}

uint32_t havenFmvAudioBlockTrans(uint32_t mode, uint32_t iopBuf, uint32_t size, uint32_t startAddr)
{
    HavenFmvAudioState &st = havenFmvAudio();
    const uint32_t direction = mode & 0x0Fu;
    std::lock_guard<std::mutex> lock(st.parserMutex);
    if (direction == 2u) // SD_TRANS_MODE_STOP
    {
        const uint32_t status = st.currentVirtualIopStatusLocked();
        st.iopPausedOffset = (status & 0x00FFFFFFu) - (st.iopBufBase & 0x00FFFFFFu);
        st.blockActive = false;
        st.playing.store(false, std::memory_order_release);
        if (std::getenv("PS2X_PERF_LOG") != nullptr)
        {
            std::fprintf(stderr,
                         "[haven-fmv-audio] BlockTrans STOP (played=%llu frames, queued=%llu, underruns=%llu)\n",
                         static_cast<unsigned long long>(st.readFrames.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(st.writeFrames.load(std::memory_order_relaxed) -
                                                         st.readFrames.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(st.underruns.load(std::memory_order_relaxed)));
        }
        return status;
    }

    if (iopBuf != 0u && size != 0u)
    {
        st.iopBufBase = iopBuf & 0x00FFFFFFu;
        st.iopBufSize = size;
        st.blockLoop = (mode & 0x10u) != 0u;
        const uint32_t startMasked = (startAddr != 0u ? startAddr : iopBuf) & 0x00FFFFFFu;
        const uint32_t off = (startMasked >= st.iopBufBase) ? (startMasked - st.iopBufBase) : 0u;
        st.iopStartOffset = (off < size) ? off : 0u;
        st.playedSinceStart.store(0u, std::memory_order_release);
        st.blockStartTime = std::chrono::steady_clock::now();
        st.blockActive = true;
        havenFmvAudioEnsureHostStream();
        st.playing.store(true, std::memory_order_release);
        if (std::getenv("PS2X_PERF_LOG") != nullptr)
        {
            std::fprintf(stderr,
                         "[haven-fmv-audio] BlockTrans START base=0x%06x size=0x%x off=0x%x (queued=%llu frames, volL=0x%x volR=0x%x)\n",
                         st.iopBufBase, st.iopBufSize, st.iopStartOffset,
                         static_cast<unsigned long long>(st.writeFrames.load(std::memory_order_relaxed) -
                                                         st.readFrames.load(std::memory_order_relaxed)),
                         static_cast<unsigned>(st.volL.load(std::memory_order_relaxed) & 0xFFFF),
                         static_cast<unsigned>(st.volR.load(std::memory_order_relaxed) & 0xFFFF));
        }
        return 0u;
    }
    return 0xFFFFFFFFu;
}

uint32_t havenFmvAudioBlockTransStatus()
{
    HavenFmvAudioState &st = havenFmvAudio();
    std::lock_guard<std::mutex> lock(st.parserMutex);
    return st.currentVirtualIopStatusLocked();
}

void havenFmvAudioMixInto(int16_t *out, size_t frames)
{
    HavenFmvAudioState &st = havenFmvAudio();
    st.hostCallbackCount.fetch_add(1u, std::memory_order_relaxed);
    if (!st.playing.load(std::memory_order_acquire) || frames == 0u)
        return;

    const uint32_t epoch = st.resetEpoch.load(std::memory_order_acquire);
    if (epoch != st.cbEpoch)
    {
        st.cbEpoch = epoch;
        st.cbFrac = 0.0;
    }

    uint64_t r = st.readFrames.load(std::memory_order_relaxed);
    const uint64_t w = st.writeFrames.load(std::memory_order_acquire);
    if (w <= r)
    {
        st.underruns.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    uint64_t avail = w - r;

    // Gentle PTS / video-clock drift correction so long movies stay lip-synced even if the window pauses.
    double ratio = 1.0;
    const uint32_t vFrames = st.videoFramesPresented.load(std::memory_order_acquire);
    const int64_t vTarget = st.videoTargetAudioFrame.load(std::memory_order_acquire);
    if (vFrames >= 2u && vTarget >= 0)
    {
        const int64_t drift = static_cast<int64_t>(r) - vTarget; // + = audio ahead of video, - = audio behind
        constexpr int64_t kDeadBandFrames = 3840;                // ±80 ms: bit-exact 1.0x playback
        constexpr int64_t kHardSnapFrames = 24000;               // ±500 ms: hard resync (e.g. window drag)
        if (drift > kHardSnapFrames)
        {
            // Audio is >500 ms ahead of video: pause audio briefly until video catches up.
            st.syncHolds.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        if (drift < -kHardSnapFrames)
        {
            // Audio is >500 ms behind video: skip forward toward video target.
            const uint64_t skip = std::min<uint64_t>(static_cast<uint64_t>(-drift - kDeadBandFrames), avail);
            r += skip;
            avail -= skip;
            st.playedSinceStart.fetch_add(skip, std::memory_order_relaxed);
            st.syncDrops.fetch_add(skip, std::memory_order_relaxed);
            st.cbFrac = 0.0;
        }
        else if (drift > kDeadBandFrames)
        {
            // Slightly ahead: slow down up to 3%.
            const double norm = std::min(1.0, static_cast<double>(drift - kDeadBandFrames) / 16000.0);
            ratio = 1.0 - 0.03 * norm;
        }
        else if (drift < -kDeadBandFrames)
        {
            // Slightly behind: speed up up to 3%.
            const double norm = std::min(1.0, static_cast<double>(-drift - kDeadBandFrames) / 16000.0);
            ratio = 1.0 + 0.03 * norm;
        }
    }

    const int32_t vL = st.volL.load(std::memory_order_relaxed);
    const int32_t vR = st.volR.load(std::memory_order_relaxed);

    size_t produced = 0u;
    double phase = (ratio == 1.0) ? 0.0 : st.cbFrac;
    while (produced < frames)
    {
        const uint64_t base = static_cast<uint64_t>(phase);
        const double frac = phase - static_cast<double>(base);
        if (base >= avail || (frac > 0.0 && base + 1u >= avail))
            break;

        const size_t idx0 = static_cast<size_t>((r + base) & kHavenFmvRingMask);
        int32_t sL = st.samples[idx0 * 2u + 0u];
        int32_t sR = st.samples[idx0 * 2u + 1u];
        if (frac > 0.0)
        {
            const size_t idx1 = static_cast<size_t>((r + base + 1u) & kHavenFmvRingMask);
            const int32_t nL = st.samples[idx1 * 2u + 0u];
            const int32_t nR = st.samples[idx1 * 2u + 1u];
            sL = static_cast<int32_t>(std::lrint(sL + (nL - sL) * frac));
            sR = static_cast<int32_t>(std::lrint(sR + (nR - sR) * frac));
        }

        // Exact PS2 SPU2 BVOLL/BVOLR scaling: (sample * plainVolume) >> 15.
        const int32_t scaledL = (sL * vL) >> 15;
        const int32_t scaledR = (sR * vR) >> 15;
        out[produced * 2u + 0u] = HavenFmvAudioState::clamp16(static_cast<int32_t>(out[produced * 2u + 0u]) + scaledL);
        out[produced * 2u + 1u] = HavenFmvAudioState::clamp16(static_cast<int32_t>(out[produced * 2u + 1u]) + scaledR);
        ++produced;
        phase += ratio;
    }

    uint64_t consumed = static_cast<uint64_t>(phase);
    if (consumed > avail)
        consumed = avail;
    st.cbFrac = (ratio == 1.0) ? 0.0 : (phase - static_cast<double>(consumed));

    // Guard against concurrent reset: only advance readFrames if epoch didn't change.
    if (st.resetEpoch.load(std::memory_order_acquire) == epoch)
    {
        st.readFrames.store(r + consumed, std::memory_order_release);
        st.playedSinceStart.fetch_add(consumed, std::memory_order_relaxed);
    }

    if (produced < frames)
    {
        st.underruns.fetch_add(1u, std::memory_order_relaxed);
    }
}

void havenFmvAudioGetStats(uint64_t *outDecodedFrames, uint64_t *outPlayedFrames,
                           uint64_t *outPackets, int16_t *outPeakAbs)
{
    HavenFmvAudioState &st = havenFmvAudio();
    std::lock_guard<std::mutex> lock(st.parserMutex);
    if (outDecodedFrames)
        *outDecodedFrames = st.totalFramesDecoded;
    if (outPlayedFrames)
        *outPlayedFrames = st.readFrames.load(std::memory_order_relaxed);
    if (outPackets)
        *outPackets = st.totalPssPackets;
    if (outPeakAbs)
        *outPeakAbs = st.peakAbsSample;
}

} // extern "C"
