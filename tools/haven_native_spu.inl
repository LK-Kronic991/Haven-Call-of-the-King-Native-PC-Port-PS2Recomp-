// haven-local (#9, native sound): native SPU2 voice engine.
//
// Replaces the emulated SPU2 for the game's sound driver. The driver (NUSOUND2.IRX, recompiled to C++ in
// haven_nusound2_rec.inl) talks to it through the libsd calls in haven_native_sound.inl; the PC audio
// callback (fillHostAudio in ps2_audio_stream.cpp) pulls 48 kHz stereo straight from render(), so playback
// runs on the PC's audio clock, not on emulated time.
//
// What is modelled (what Haven's driver uses): 2 cores x 24 voices, 2 MB sound RAM, PS-ADPCM decoding with
// loop start / loop end / repeat flags, pitch (0x1000 = 48 kHz, 4-point interpolation), the SPU2 ADSR
// envelope (attack / decay / sustain / release, linear and exponential), voice volumes (fixed mode), KON /
// KOFF / ENDX, SSA / LSAX / NAX, VMIXL / VMIXR dry mix, master volume, and core-0 AutoDMA PCM input
// (sceSdBlockTrans). Not modelled: reverb (the game never enables effects), noise, pitch modulation,
// volume sweeps (held at their current level).

namespace haven_spu
{
    constexpr uint32_t kRamBytes = 2u * 1024u * 1024u;
    constexpr uint32_t kRamMask = kRamBytes - 1u;
    constexpr int kVoices = 24;

    inline int16_t clamp16(int32_t v)
    {
        return static_cast<int16_t>(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
    }

    // Fixed-mode SPU volume register -> signed 16-bit gain (0x3FFF ~ 1.0). Sweep mode keeps the last level.
    inline int32_t volumeFromReg(uint16_t reg, int32_t current)
    {
        if (reg & 0x8000u)
            return current;
        return static_cast<int16_t>(static_cast<uint16_t>(reg << 1));
    }

    struct Voice
    {
        uint16_t volReg[2] = {0, 0};
        int32_t vol[2] = {0, 0};
        uint16_t pitch = 0;
        uint16_t adsr1 = 0, adsr2 = 0;
        uint32_t ssa = 0, lsa = 0;

        // playback state
        bool on = false;          // producing samples
        bool freshKeyOn = false;  // keyed on, not rendered yet (ENVX reads as non-zero meanwhile)
        int phase = 4;            // 0 attack, 1 decay, 2 sustain, 3 release, 4 off
        int32_t env = 0;
        uint32_t envCounter = 0;
        uint32_t blockAddr = 0;   // byte address of the block being played (NAX)
        uint8_t blockFlags = 0;
        int16_t block[28] = {};
        int blockPos = 0;
        int32_t prev1 = 0, prev2 = 0; // ADPCM predictor history
        uint32_t counter = 0;     // 12-bit fractional sample position
        int16_t hist[4] = {};     // last 4 decoded samples for interpolation
        int32_t lastOut = 0;
    };

    struct Core
    {
        Voice v[kVoices];
        uint32_t endx = 0;
        uint32_t vmixL = 0xFFFFFFu, vmixR = 0xFFFFFFu, vmixEL = 0, vmixER = 0;
        uint32_t pmon = 0, non = 0;
        uint16_t mvolReg[2] = {0, 0};
        int32_t mvol[2] = {0, 0};
        uint16_t evolReg[2] = {0, 0}, avolReg[2] = {0, 0}, bvolReg[2] = {0, 0}, mmix = 0;
        uint32_t esa = 0, eea = 0, tsa = 0, irqa = 0;
        uint32_t attr = 0;

        // AutoDMA (sceSdBlockTrans) PCM input
        bool admaOn = false;
        bool admaLoop = false;
        uint32_t admaIop = 0, admaSize = 0, admaPos = 0; // bytes; buffer = blocks of 512 B left + 512 B right
    };

    struct Spu2
    {
        std::mutex mutex;
        uint8_t *ram = nullptr; // kRamBytes
        Core core[2];
        std::atomic<uint64_t> renderedFrames{0};
        std::atomic<int64_t> lastRenderNs{0}; // steady_clock time of the last render from the audio device
        std::atomic<uint64_t> keyOns{0};
        const uint8_t *iopRam = nullptr; // for AutoDMA (owned by haven_snd)
        uint32_t iopMask = 0;
        bool warnedPmon = false, warnedNoise = false;

        Spu2()
        {
            ram = new uint8_t[kRamBytes + 64u]();
        }

        void reset()
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::memset(ram, 0, kRamBytes);
            for (Core &c : core)
                c = Core{};
        }

        // ---------------------------------------------------------------- ADPCM
        void decodeBlock(Voice &v)
        {
            static const int32_t kF0[16] = {0, 60, 115, 98, 122, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            static const int32_t kF1[16] = {0, 0, -52, -55, -60, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            const uint8_t *b = ram + (v.blockAddr & kRamMask & ~15u);
            const int shift = b[0] & 0x0F;
            const int filter = (b[0] >> 4) & 0x0F;
            v.blockFlags = b[1];
            if (v.blockFlags & 4u)
                v.lsa = v.blockAddr & ~15u; // loop start
            const int32_t f0 = kF0[filter], f1 = kF1[filter];
            const int sh = shift > 12 ? 9 : shift; // shifts 13-15 behave like 9 on hardware
            for (int i = 0; i < 28; ++i)
            {
                const uint8_t byte = b[2 + (i >> 1)];
                int32_t nib = (i & 1) ? (byte >> 4) : (byte & 0x0F);
                int32_t s = static_cast<int16_t>(static_cast<uint16_t>(nib << 12)) >> sh;
                s += (v.prev1 * f0 + v.prev2 * f1 + 32) >> 6;
                s = clamp16(s);
                v.prev2 = v.prev1;
                v.prev1 = s;
                v.block[i] = static_cast<int16_t>(s);
            }
            v.blockPos = 0;
        }

        void nextBlock(Core &c, int idx, Voice &v)
        {
            const uint8_t flags = v.blockFlags;
            if (flags & 1u) // loop end
            {
                c.endx |= 1u << idx;
                v.blockAddr = v.lsa & ~15u;
                if (!(flags & 2u)) // no repeat: the voice stops
                {
                    v.phase = 4;
                    v.env = 0;
                    v.on = false;
                    return;
                }
            }
            else
            {
                v.blockAddr = (v.blockAddr + 16u) & kRamMask;
            }
            decodeBlock(v);
        }

        // ---------------------------------------------------------------- ADSR
        static void envStep(Voice &v, int rate, bool exponential, bool decrease)
        {
            const int shift = rate >> 2;
            int32_t step = decrease ? (-8 + (rate & 3)) : (7 - (rate & 3));
            uint32_t cycles = 1u << (shift > 11 ? (shift - 11) : 0);
            if (shift < 11)
                step <<= (11 - shift);
            if (exponential && !decrease && v.env > 0x6000)
                cycles *= 4u;
            if (exponential && decrease)
                step = (step * v.env) >> 15;
            if (++v.envCounter < cycles)
                return;
            v.envCounter = 0;
            v.env += step;
            if (v.env > 0x7FFF)
                v.env = 0x7FFF;
            if (v.env < 0)
                v.env = 0;
        }

        static void tickEnvelope(Voice &v)
        {
            switch (v.phase)
            {
            case 0: // attack
                envStep(v, (v.adsr1 >> 8) & 0x7F, (v.adsr1 & 0x8000u) != 0, false);
                if (v.env >= 0x7FFF)
                {
                    v.env = 0x7FFF;
                    v.phase = 1;
                    v.envCounter = 0;
                }
                break;
            case 1: // decay (always exponential, down to the sustain level)
            {
                const int32_t level = (std::min<int32_t>)(((v.adsr1 & 0x0F) + 1) * 0x800, 0x7FFF);
                envStep(v, ((v.adsr1 >> 4) & 0x0F) << 2, true, true);
                if (v.env <= level)
                {
                    v.phase = 2;
                    v.envCounter = 0;
                }
                break;
            }
            case 2: // sustain
                envStep(v, (v.adsr2 >> 6) & 0x7F, (v.adsr2 & 0x8000u) != 0, (v.adsr2 & 0x4000u) != 0);
                break;
            case 3: // release
                envStep(v, (v.adsr2 & 0x1F) << 2, (v.adsr2 & 0x0020u) != 0, true);
                if (v.env <= 0)
                {
                    v.env = 0;
                    v.phase = 4;
                    v.on = false;
                }
                break;
            default:
                break;
            }
        }

        // ---------------------------------------------------------------- voice sample
        int32_t voiceSample(Core &c, int idx, Voice &v)
        {
            // 4-point (Catmull-Rom) interpolation between hist[1] and hist[2] (hist[3] is the newest sample)
            const float t = static_cast<float>(v.counter & 0xFFFu) * (1.0f / 4096.0f);
            const float p0 = v.hist[0], p1 = v.hist[1], p2 = v.hist[2], p3 = v.hist[3];
            const float s = p1 + 0.5f * t * ((p2 - p0) + t * ((2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) +
                                                               t * (3.0f * (p1 - p2) + p3 - p0)));
            const int32_t out = clamp16(static_cast<int32_t>(std::lrint(s)));

            uint32_t step = v.pitch > 0x3FFFu ? 0x3FFFu : v.pitch;
            v.counter += step;
            while (v.counter >= 0x1000u && v.on)
            {
                v.counter -= 0x1000u;
                v.hist[0] = v.hist[1];
                v.hist[1] = v.hist[2];
                v.hist[2] = v.hist[3];
                v.hist[3] = v.block[v.blockPos];
                if (++v.blockPos >= 28)
                    nextBlock(c, idx, v);
            }
            return out;
        }

        // ---------------------------------------------------------------- key on / off
        void keyOn(Core &c, int idx)
        {
            Voice &v = c.v[idx];
            v.on = true;
            v.freshKeyOn = true;
            v.phase = 0;
            v.env = 0;
            v.envCounter = 0;
            v.counter = 0;
            v.prev1 = v.prev2 = 0;
            std::memset(v.hist, 0, sizeof(v.hist));
            v.blockAddr = v.ssa & kRamMask & ~15u;
            decodeBlock(v);
            c.endx &= ~(1u << idx);
            keyOns.fetch_add(1u, std::memory_order_relaxed);
        }

        void keyOff(Core &c, int idx)
        {
            Voice &v = c.v[idx];
            if (v.phase < 3)
            {
                v.phase = 3;
                v.envCounter = 0;
            }
        }

        // ---------------------------------------------------------------- render
        // Adds `frames` of 48 kHz stereo into `out` (saturating).
        void render(int16_t *out, size_t frames, bool fromDevice = true)
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (fromDevice)
                lastRenderNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch()).count(),
                                   std::memory_order_relaxed);
            for (size_t f = 0; f < frames; ++f)
            {
                int32_t mixL = 0, mixR = 0;
                for (int ci = 0; ci < 2; ++ci)
                {
                    Core &c = core[ci];
                    int32_t dryL = 0, dryR = 0;
                    for (int i = 0; i < kVoices; ++i)
                    {
                        Voice &v = c.v[i];
                        if (!v.on)
                            continue;
                        v.freshKeyOn = false;
                        const int32_t s = voiceSample(c, i, v);
                        const int32_t e = (s * v.env) >> 15;
                        v.lastOut = e;
                        if (c.vmixL & (1u << i))
                            dryL += (e * v.vol[0]) >> 15;
                        if (c.vmixR & (1u << i))
                            dryR += (e * v.vol[1]) >> 15;
                        tickEnvelope(v);
                    }
                    if (c.admaOn && iopRam && c.admaSize >= 1024u)
                    {
                        const uint32_t frame = c.admaPos >> 1; // sample index within the L/R block layout
                        const uint32_t blk = frame >> 8, within = frame & 0xFFu;
                        const uint32_t addrL = c.admaIop + blk * 1024u + within * 2u;
                        int16_t l, r;
                        std::memcpy(&l, iopRam + (addrL & iopMask), 2);
                        std::memcpy(&r, iopRam + ((addrL + 512u) & iopMask), 2);
                        const int32_t bvl = volumeFromReg(c.bvolReg[0], 0x7FFE);
                        const int32_t bvr = volumeFromReg(c.bvolReg[1], 0x7FFE);
                        dryL += (l * bvl) >> 15;
                        dryR += (r * bvr) >> 15;
                        c.admaPos += 2u;
                        if (c.admaPos >= c.admaSize / 2u) // admaPos counts bytes of one channel
                        {
                            c.admaPos = 0;
                            if (!c.admaLoop)
                                c.admaOn = false;
                        }
                    }
                    mixL += (clamp16(dryL) * c.mvol[0]) >> 15;
                    mixR += (clamp16(dryR) * c.mvol[1]) >> 15;
                }
                out[f * 2u + 0u] = clamp16(out[f * 2u + 0u] + mixL);
                out[f * 2u + 1u] = clamp16(out[f * 2u + 1u] + mixR);
            }
            renderedFrames.fetch_add(frames, std::memory_order_relaxed);
        }

        // ---------------------------------------------------------------- libsd register interface
        // entry layout (libsd): voice params = (param << 8) | (voice << 1) | core; core params likewise
        // without the voice; switches = (switch << 8) | core; addresses = (addr << 8) | (voice << 1) | core.
        void setParam(uint32_t entry, uint32_t value)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const int ci = entry & 1u;
            const int vi = (entry >> 1) & 0x1Fu;
            Core &c = core[ci];
            const uint32_t p = (entry >> 8) & 0xFFu;
            const uint16_t val = static_cast<uint16_t>(value);
            if (vi >= kVoices && p < 8u)
                return;
            Voice &v = c.v[vi < kVoices ? vi : 0];
            switch (p)
            {
            case 0x00: v.volReg[0] = val; v.vol[0] = volumeFromReg(val, v.vol[0]); break;
            case 0x01: v.volReg[1] = val; v.vol[1] = volumeFromReg(val, v.vol[1]); break;
            case 0x02: v.pitch = val; break;
            case 0x03: v.adsr1 = val; break;
            case 0x04: v.adsr2 = val; break;
            case 0x05: v.env = val & 0x7FFFu; break;
            case 0x09: c.mvolReg[0] = val; c.mvol[0] = volumeFromReg(val, c.mvol[0]); break;
            case 0x0A: c.mvolReg[1] = val; c.mvol[1] = volumeFromReg(val, c.mvol[1]); break;
            case 0x0B: c.evolReg[0] = val; break;
            case 0x0C: c.evolReg[1] = val; break;
            case 0x0D: c.avolReg[0] = val; break;
            case 0x0E: c.avolReg[1] = val; break;
            case 0x0F: c.bvolReg[0] = val; break;
            case 0x10: c.bvolReg[1] = val; break;
            case 0x08: c.mmix = val; break;
            default: break;
            }
        }

        uint32_t getParam(uint32_t entry)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const int ci = entry & 1u;
            const int vi = (entry >> 1) & 0x1Fu;
            Core &c = core[ci];
            const uint32_t p = (entry >> 8) & 0xFFu;
            Voice &v = c.v[vi < kVoices ? vi : 0];
            switch (p)
            {
            case 0x00: return v.volReg[0];
            case 0x01: return v.volReg[1];
            case 0x02: return v.pitch;
            case 0x03: return v.adsr1;
            case 0x04: return v.adsr2;
            case 0x05: // ENVX: a voice keyed on but not rendered yet reads as started (attack begins at 0)
                return (v.freshKeyOn && v.env == 0) ? 1u : static_cast<uint32_t>(v.env);
            case 0x06: return static_cast<uint16_t>(v.vol[0] >> 1);
            case 0x07: return static_cast<uint16_t>(v.vol[1] >> 1);
            case 0x09: return c.mvolReg[0];
            case 0x0A: return c.mvolReg[1];
            case 0x0B: return c.evolReg[0];
            case 0x0C: return c.evolReg[1];
            case 0x0D: return c.avolReg[0];
            case 0x0E: return c.avolReg[1];
            case 0x0F: return c.bvolReg[0];
            case 0x10: return c.bvolReg[1];
            case 0x11: return static_cast<uint16_t>(c.mvol[0] >> 1);
            case 0x12: return static_cast<uint16_t>(c.mvol[1] >> 1);
            case 0x08: return c.mmix;
            default: return 0;
            }
        }

        void setSwitch(uint32_t entry, uint32_t value)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[entry & 1u];
            const uint32_t sw = (entry >> 8) & 0xFFu;
            value &= 0xFFFFFFu;
            switch (sw)
            {
            case 0x13: c.pmon = value; if (value && !warnedPmon) { warnedPmon = true; std::fprintf(stderr, "[haven-sound] pitch modulation requested (not modelled)\n"); } break;
            case 0x14: c.non = value; if (value && !warnedNoise) { warnedNoise = true; std::fprintf(stderr, "[haven-sound] noise voices requested (not modelled)\n"); } break;
            case 0x15:
                for (int i = 0; i < kVoices; ++i)
                    if (value & (1u << i))
                        keyOn(c, i);
                break;
            case 0x16:
                for (int i = 0; i < kVoices; ++i)
                    if (value & (1u << i))
                        keyOff(c, i);
                break;
            case 0x17: c.endx = 0; break; // writing ENDX clears it
            case 0x18: c.vmixL = value; break;
            case 0x19: c.vmixEL = value; break;
            case 0x1A: c.vmixR = value; break;
            case 0x1B: c.vmixER = value; break;
            default: break;
            }
        }

        uint32_t getSwitch(uint32_t entry)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[entry & 1u];
            switch ((entry >> 8) & 0xFFu)
            {
            case 0x13: return c.pmon;
            case 0x14: return c.non;
            case 0x17: return c.endx;
            case 0x18: return c.vmixL;
            case 0x19: return c.vmixEL;
            case 0x1A: return c.vmixR;
            case 0x1B: return c.vmixER;
            default: return 0;
            }
        }

        void setAddr(uint32_t entry, uint32_t value)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[entry & 1u];
            const int vi = (entry >> 1) & 0x1Fu;
            value &= kRamMask;
            switch ((entry >> 8) & 0xFFu)
            {
            case 0x1C: c.esa = value; break;
            case 0x1D: c.eea = value; break;
            case 0x1E: c.tsa = value; break;
            case 0x1F: c.irqa = value; break;
            case 0x20: if (vi < kVoices) c.v[vi].ssa = value & ~15u; break;
            case 0x21: if (vi < kVoices) c.v[vi].lsa = value & ~15u; break;
            case 0x22: break; // NAX is read-only
            default: break;
            }
        }

        uint32_t getAddr(uint32_t entry)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[entry & 1u];
            const int vi = (entry >> 1) & 0x1Fu;
            switch ((entry >> 8) & 0xFFu)
            {
            case 0x1C: return c.esa;
            case 0x1D: return c.eea;
            case 0x1E: return c.tsa;
            case 0x1F: return c.irqa;
            case 0x20: return vi < kVoices ? c.v[vi].ssa : 0u;
            case 0x21: return vi < kVoices ? c.v[vi].lsa : 0u;
            case 0x22: return vi < kVoices ? (c.v[vi].blockAddr & ~15u) : 0u;
            default: return 0;
            }
        }

        void setCoreAttr(uint32_t entry, uint32_t value)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[entry & 1u];
            const uint32_t bit = (entry >> 1) & 0x7u;
            if (value)
                c.attr |= 1u << bit;
            else
                c.attr &= ~(1u << bit);
        }

        uint32_t getCoreAttr(uint32_t entry)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const Core &c = core[entry & 1u];
            return (c.attr >> ((entry >> 1) & 0x7u)) & 1u;
        }

        int activeVoices()
        {
            std::lock_guard<std::mutex> lock(mutex);
            int n = 0;
            for (const Core &c : core)
                for (const Voice &v : c.v)
                    n += v.on ? 1 : 0;
            return n;
        }

        // sound RAM <-> IOP RAM (sceSdVoiceTrans); spuAddr in bytes
        void writeRam(uint32_t spuAddr, const uint8_t *src, uint32_t size)
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (uint32_t i = 0; i < size;)
            {
                const uint32_t a = (spuAddr + i) & kRamMask;
                const uint32_t n = (std::min)(size - i, kRamBytes - a);
                std::memcpy(ram + a, src + i, n);
                i += n;
            }
        }

        void readRam(uint32_t spuAddr, uint8_t *dst, uint32_t size)
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (uint32_t i = 0; i < size;)
            {
                const uint32_t a = (spuAddr + i) & kRamMask;
                const uint32_t n = (std::min)(size - i, kRamBytes - a);
                std::memcpy(dst + i, ram + a, n);
                i += n;
            }
        }

        // AutoDMA (core 0/1). mode: low 2 bits 0 write, 2 stop, 3 write from offset; 0x10 = loop.
        uint32_t blockTrans(int ci, uint32_t mode, uint32_t iopAddr, uint32_t size, uint32_t startOffset)
        {
            std::lock_guard<std::mutex> lock(mutex);
            Core &c = core[ci & 1];
            const uint32_t op = mode & 3u;
            if (op == 2u)
            {
                c.admaOn = false;
                return 0;
            }
            c.admaIop = iopAddr;
            c.admaSize = size & ~1023u;
            c.admaLoop = (mode & 0x10u) != 0;
            c.admaPos = 0;
            if (op == 3u && startOffset > iopAddr && startOffset < iopAddr + size)
            {
                // startOffset is an IOP address inside the buffer: convert to the per-channel byte position
                const uint32_t off = startOffset - iopAddr;
                c.admaPos = (off / 1024u) * 512u + (off % 512u);
            }
            c.admaOn = c.admaSize != 0u;
            return 0;
        }

        uint32_t blockTransStatus(int ci)
        {
            std::lock_guard<std::mutex> lock(mutex);
            const Core &c = core[ci & 1];
            if (!c.admaOn || c.admaSize == 0u)
                return 0;
            const uint32_t perChannel = c.admaSize / 2u;
            const uint32_t half = (c.admaPos >= perChannel / 2u) ? 1u : 0u;
            const uint32_t frame = c.admaPos >> 1;
            const uint32_t addr = c.admaIop + (frame >> 8) * 1024u + (frame & 0xFFu) * 2u;
            return (half << 24) | (addr & 0xFFFFFFu);
        }
    };

    inline Spu2 &spu()
    {
        static Spu2 *s = new Spu2(); // never destroyed: the audio thread may still run at exit
        return *s;
    }
} // namespace haven_spu
