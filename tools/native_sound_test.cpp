// Headless test of the native sound driver (tools/haven_native_sound.inl).
// Acts as Haven's EE side: sends MultiStream command lists over the native RPC exactly as
// SOUND_StartCommand/AddData/EndCommand + FlushIOPCommand build them, parses the status block like
// SOUND_CopyIOPBuffer, and pulls audio like the host audio callback.
//
// build (from tools\, MSYS2 UCRT64 shell): g++ -std=c++20 -O2 -pthread -I. native_sound_test.cpp -o native_sound_test
// run:   ./native_sound_test ../extracted [out.wav]
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

// ---- minimal native disc store (same LBN scheme as haven_native_disc.inl)
namespace fakedisc
{
    struct E { std::string key; std::filesystem::path path; uint64_t size; uint32_t lbn, sectors; };
    std::vector<E> entries;
    std::string norm(std::string s)
    {
        for (char &c : s) { if (c == '\\') c = '/'; c = (char)std::tolower((unsigned char)c); }
        while (!s.empty() && s[0] == '/') s.erase(0, 1);
        auto semi = s.find(';'); if (semi != std::string::npos) s = s.substr(0, semi);
        return s;
    }
    void index(const std::filesystem::path &root)
    {
        std::vector<std::pair<std::string, std::filesystem::path>> f;
        for (auto &it : std::filesystem::recursive_directory_iterator(root))
            if (it.is_regular_file())
                f.push_back({norm(std::filesystem::relative(it.path(), root).generic_string()), it.path()});
        std::sort(f.begin(), f.end());
        uint32_t lbn = 0x100000;
        for (auto &x : f)
        {
            E e{x.first, x.second, std::filesystem::file_size(x.second), lbn, 0};
            e.sectors = (uint32_t)std::max<uint64_t>(1, (e.size + 2047) / 2048);
            lbn += e.sectors + 1;
            entries.push_back(e);
        }
    }
}
extern "C" bool havenNativeDiscResolvePathC(const char *, const char *ps2Path, char *, size_t, uint64_t *size, uint32_t *lbn, uint32_t *sectors, uint32_t *idx)
{
    std::string k = fakedisc::norm(ps2Path);
    for (uint32_t i = 0; i < fakedisc::entries.size(); ++i)
        if (fakedisc::entries[i].key == k)
        {
            auto &e = fakedisc::entries[i];
            if (size) *size = e.size; if (lbn) *lbn = e.lbn; if (sectors) *sectors = e.sectors; if (idx) *idx = i;
            return true;
        }
    return false;
}
extern "C" bool havenNativeDiscReadEntry(uint32_t i, uint64_t off, uint8_t *dst, size_t n, bool pad, size_t *got)
{
    auto &e = fakedisc::entries.at(i);
    FILE *f = fopen(e.path.string().c_str(), "rb");
    if (!f) return false;
    fseek(f, (long)off, SEEK_SET);
    size_t r = fread(dst, 1, n, f);
    fclose(f);
    if (pad && r < n) memset(dst + r, 0, n - r);
    if (got) *got = r;
    return true;
}
extern "C" bool havenNativeDiscReadLbn(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t n)
{
    for (uint32_t i = 0; i < fakedisc::entries.size(); ++i)
    {
        auto &e = fakedisc::entries[i];
        if (lbn >= e.lbn && lbn < e.lbn + e.sectors)
            return havenNativeDiscReadEntry(i, (uint64_t)(lbn - e.lbn) * 2048u, dst, n, true, nullptr);
    }
    return false;
}
extern "C" void havenFmvAudioEnsureHostStream() {}

#include "haven_native_sound.inl"

// ---- EE side
static std::vector<uint8_t> ee(32u << 20);
constexpr uint32_t kSend = 0x4f3000, kRecv = 0x4f5000;

struct Cmds
{
    std::vector<uint16_t> d{0};
    int count = 0;
    void add(int cmd, std::vector<uint16_t> data)
    {
        d.push_back((uint16_t)cmd); d.push_back((uint16_t)data.size());
        d.insert(d.end(), data.begin(), data.end()); ++count;
    }
    void addName(int cmd, std::vector<uint16_t> head, const std::string &name)
    {
        std::vector<uint16_t> data = head;
        std::vector<uint8_t> bytes(name.begin(), name.end()); bytes.push_back(0);
        if (bytes.size() & 1) bytes.push_back(0);
        // EE: counter += (strlen+2)/2 halfwords
        size_t hw = (name.size() + 2) / 2;
        bytes.resize(hw * 2, 0);
        for (size_t i = 0; i < hw; ++i) data.push_back((uint16_t)(bytes[2 * i] | (bytes[2 * i + 1] << 8)));
        add(cmd, data);
    }
};

struct Status
{
    int n = 0;
    struct S { int stream, chan, half, cd; uint32_t spu, id; bool active; int type; uint32_t waddr; int32_t poff; } s[48];
    int32_t iopRequestLoad = -1; int streamBusy = 0; uint32_t memEnd = 0; int stereo = 0;
    uint8_t key[48];
};

static Status flush(Cmds &c, uint16_t loadAck = 0xFFFF, bool print = false)
{
    c.add(9, {loadAck, 0});
    c.d[0] = (uint16_t)c.count;
    std::memcpy(ee.data() + kSend, c.d.data(), c.d.size() * 2);
    havenNativeSoundRpc(ee.data(), 0x12345, 0, kSend, 4096, kRecv, 2048);
    Status st;
    const uint32_t *w = (const uint32_t *)(ee.data() + kRecv);
    st.n = (int)w[0];
    int p = 1;
    for (int i = 0; i < st.n && i < 48; ++i, p += 6)
    {
        uint32_t a = w[p];
        st.s[i] = {(int)((a >> 4) & 63), (int)((a >> 10) & 63), (int)((a >> 2) & 3), (int)(a & 3), w[p + 1], w[p + 2] & 0xFFFF,
                   (w[p + 2] >> 31) != 0, (int)(w[p + 3] & 0xFF), w[p + 4], (int32_t)w[p + 5]};
    }
    int t = 6 * st.n;
    st.iopRequestLoad = (int32_t)w[t + 2];
    st.streamBusy = (int)w[t + 3];
    st.memEnd = w[t + 4];
    st.stereo = (int)w[t + 5];
    for (int k = 0; k < 3; ++k)
        for (int j = 0; j < 16; ++j) st.key[k * 16 + j] = (w[t + 6 + k] >> (30 - 2 * j)) & 3;
    if (print)
    {
        printf("  status: %d active streams, IOPRequestLoad=%d busy=%d memEnd=0x%x\n", st.n, st.iopRequestLoad, st.streamBusy, st.memEnd);
        for (int i = 0; i < st.n; ++i)
            printf("    stream %d chan %d id 0x%x active=%d type=%d spu=0x%x half=%d cd=%d poff=%d\n", st.s[i].stream, st.s[i].chan, st.s[i].id,
                   st.s[i].active, st.s[i].type, st.s[i].spu, st.s[i].half, st.s[i].cd, st.s[i].poff);
    }
    c = Cmds{};
    return st;
}

// audio "device": pulls 10 ms chunks in real time
static std::atomic<bool> g_run{true};
static std::vector<int16_t> g_wav;
static std::mutex g_wavMutex;
static void audioThread()
{
    auto next = std::chrono::steady_clock::now();
    std::vector<int16_t> buf(480 * 2);
    while (g_run)
    {
        next += std::chrono::milliseconds(10);
        std::this_thread::sleep_until(next);
        std::fill(buf.begin(), buf.end(), 0);
        havenNativeSoundMixInto(buf.data(), 480);
        std::lock_guard<std::mutex> l(g_wavMutex);
        g_wav.insert(g_wav.end(), buf.begin(), buf.end());
    }
}

static double rmsSince(size_t fromSample)
{
    std::lock_guard<std::mutex> l(g_wavMutex);
    double s = 0; size_t n = 0;
    for (size_t i = fromSample; i < g_wav.size(); ++i) { s += (double)g_wav[i] * g_wav[i]; ++n; }
    return n ? std::sqrt(s / n) : 0.0;
}
static size_t wavPos() { std::lock_guard<std::mutex> l(g_wavMutex); return g_wav.size(); }

static void writeWav(const char *path)
{
    std::lock_guard<std::mutex> l(g_wavMutex);
    FILE *f = fopen(path, "wb");
    uint32_t data = (uint32_t)(g_wav.size() * 2);
    auto p32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto p16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f); p32(36 + data); fwrite("WAVEfmt ", 1, 8, f); p32(16); p16(1); p16(2); p32(48000); p32(48000 * 4); p16(4); p16(16);
    fwrite("data", 1, 4, f); p32(data); fwrite(g_wav.data(), 2, g_wav.size(), f); fclose(f);
}

static void frame() { std::this_thread::sleep_for(std::chrono::milliseconds(16)); }

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: nst <extracted dir> [out.wav]\n"); return 1; }
    fakedisc::index(argv[1]);
    printf("disc: %zu files\n", fakedisc::entries.size());
    int fails = 0;
    auto check = [&](bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++fails; };

    check(havenNativeSoundLoadDriver("cdrom0:\\SYS250\\NUSOUND2.IRX;1"), "driver loads and registers its RPC server");
    std::thread audio(audioThread);

    // init_adpcm
    Cmds c;
    c.add(7, {});
    flush(c);
    c.add(42, {2});            // InitCD(DVD)
    c.add(12, {0, 0, 0});      // InitStreamData
    c.add(35, {128});          // AllocateFileMemory
    c.add(37, {128});          // AllocateSpotFXMemory
    c.add(258, {4});           // SetSfxLoadStream
    const uint32_t sizes[5] = {0x5010, 0x2d510, 0x55a10, 0x7df10, 0x7df10};
    for (int i = 0; i < 5; ++i)
        c.add(13, {(uint16_t)i, (uint16_t)(sizes[i] >> 16), (uint16_t)sizes[i], 0x2, 0x8500});
    c.add(14, {7, 0xdf10});    // InitSFXMemory
    c.add(16, {5});            // SetMaxStreamLimit
    Status st = flush(c, 0xFFFF, true);
    check(st.n == 0, "init: no streams active");

    // CreateFiles
    struct F { uint16_t id; const char *name; } files[] = {
        {0x1001, "CDROM0:\\DATA\\HSFX1\\HVJUMP1.VAG"},
        {0x1002, "CDROM0:\\DATA\\HSFX1\\WHOOSH.VAG"},
        {0x1003, "CDROM0:\\DATA\\HSFX1\\HVSPLASH.VAG"},
        {0x2001, "CDROM0:\\DATA\\MUSIC\\HTOWN_L.VAG"},
        {0x2002, "CDROM0:\\DATA\\MUSIC\\HTOWN_R.VAG"},
    };
    for (auto &f : files)
    {
        c.addName(31, {f.id, 0, 48}, f.name);
        flush(c);
    }

    // TransferSFXToSPU(0x1001, stream 4): PlayStream type 127 then grant IOP load requests until done
    auto loadSfx = [&](uint16_t id, int stream) -> bool
    {
        c.add(1, {id, (uint16_t)(0 | (stream << 8)), 0, 0, 0, 127, 0});
        Status s = flush(c);
        for (int i = 0; i < 300; ++i)
        {
            frame();
            uint16_t ack = s.iopRequestLoad >= 0 ? (uint16_t)s.iopRequestLoad : 0xFFFF;
            s = flush(c, ack);
            bool active = false;
            for (int k = 0; k < s.n; ++k)
                if (s.s[k].stream == stream) active = true;
            if (!active && i > 2)
            {
                printf("  sfx 0x%x loaded after %d frames\n", id, i);
                return true;
            }
        }
        flush(c, 0xFFFF, true);
        return false;
    };
    // NuSoundUpdate: SFX request table (cmd 256) = bitmask over the file slots; the driver loads each
    // requested sample into its SFX memory (floating SFX), one at a time, as the EE grants CD access.
    c.add(256, {0x0007});
    st = flush(c);
    for (int i = 0; i < 90; ++i)
    {
        frame();
        uint16_t ack = st.iopRequestLoad >= 0 ? (uint16_t)st.iopRequestLoad : 0xFFFF;
        c.add(256, {0x0007}); // NuSoundUpdate re-sends the table every frame
        st = flush(c, ack);
    }
    {
        // spot-FX list: (id, spu address) pairs at JSPOTFX
        uint32_t list = haven_snd::IOP_LW(haven_snd::nus2::kSym_JSPOTFX);
        int found = 0;
        for (int i = 0; i < 128; ++i)
        {
            uint32_t id = haven_snd::IOP_LW(list + i * 8), addr = haven_snd::IOP_LW(list + i * 8 + 4);
            if (id >= 0x1001 && id <= 0x1003) { ++found; printf("  spot fx 0x%x at SPU 0x%x\n", id, addr); }
        }
        check(found == 3, "SFX request table loads 3 samples into SPU RAM");
    }
    // PlaySFX(0x1001) on channel 10: [id, chan, volL, volR, pitch, adsr]
    size_t mark = wavPos();
    c.add(0, {0x1001, 10, 0x3fff, 0x3fff, 0x1000, 0x000f});
    st = flush(c);
    int keyWhilePlaying = -1;
    for (int i = 0; i < 40; ++i)
    {
        frame();
        st = flush(c);
        if (i == 2) keyWhilePlaying = st.key[10];
    }
    printf("  key status ch10: %d while playing, %d after the one-shot ended\n", keyWhilePlaying, st.key[10]);
    check(keyWhilePlaying == 1 && st.key[10] == 0, "key status: 1 while the SFX plays, 0 when it has ended");
    double r1 = rmsSince(mark);
    printf("  sfx rms %.1f, SPU key-ons %llu\n", r1, (unsigned long long)haven_spu::spu().keyOns.load());
    check(r1 > 50.0, "PlaySFX produces sound");

    // music: stream 1 (L) chan 0 + stream 2 (R) chan 1, ADPCM type 0 with load grants each frame
    mark = wavPos();
    c.add(1, {0x2001, (uint16_t)(0 | (1 << 8)), 0x3fff, 0, 0x1000, 0, 0});
    c.add(1, {0x2002, (uint16_t)(1 | (2 << 8)), 0, 0x3fff, 0x1000, 0, 0});
    st = flush(c, 0xFFFF, true);
    int maxActive = 0;
    for (int i = 0; i < 400; ++i)
    {
        frame();
        uint16_t ack = st.iopRequestLoad >= 0 ? (uint16_t)st.iopRequestLoad : 0xFFFF;
        st = flush(c, ack, i % 100 == 0);
        maxActive = std::max(maxActive, st.n);
    }
    double r2 = rmsSince(mark);
    printf("  music rms %.1f, cd reads %llu\n", r2, (unsigned long long)haven_snd::K().cdReads.load());
    check(maxActive >= 2 && r2 > 200.0, "music streams (2 x ADPCM from disc) play for 6+ s");
    check(st.n >= 2, "music still streaming after 6 s (buffers refilled)");

    // game-clock following: a scene at 36 vblanks/s plays sound at 0.6x, back to 1.0x at 60
    {
        auto measure = [&](double vps) {
            std::atomic<bool> go{true};
            std::thread vs([&] {
                uint64_t tick = 100000; auto t0 = std::chrono::steady_clock::now(); double acc = 0;
                while (go) { std::this_thread::sleep_for(std::chrono::milliseconds(16));
                    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    tick = 100000 + (uint64_t)(el * vps); havenNativeSoundNoteVsync(tick); (void)acc; }
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // settle
            uint64_t r0 = haven_spu::spu().renderedFrames.load(); size_t w0 = wavPos();
            for (int i = 0; i < 90; ++i) { frame(); uint16_t ack = st.iopRequestLoad >= 0 ? (uint16_t)st.iopRequestLoad : 0xFFFF; st = flush(c, ack); }
            uint64_t r1 = haven_spu::spu().renderedFrames.load(); size_t w1 = wavPos();
            go = false; vs.join();
            return (double)(r1 - r0) / ((w1 - w0) / 2.0);
        };
        double slow = measure(36.0), normal = measure(60.0);
        printf("  sound speed at 36 vps: %.3f, at 60 vps: %.3f\n", slow, normal);
        check(std::fabs(slow - 0.6) < 0.05 && std::fabs(normal - 1.0) < 0.02, "sound follows the game clock (0.6x at 36 vps, 1.0x at 60)");
    }

    // stop
    c.add(5, {1}); c.add(5, {2});
    st = flush(c, 0xFFFF, true);
    for (int i = 0; i < 10; ++i) { frame(); st = flush(c); }
    check(st.n == 0, "StopStream stops both streams");

    {
        uint64_t calls, ns, reads, ticks, kons, frames;
        havenNativeSoundGetStats(&calls, &ns, &reads, &ticks, &kons, &frames);
        printf("  stats: %llu RPCs, %.1f us/RPC avg, %llu CD reads, %llu timer ticks, %llu key-ons, %llu frames rendered\n",
               (unsigned long long)calls, calls ? ns / 1000.0 / calls : 0.0, (unsigned long long)reads, (unsigned long long)ticks,
               (unsigned long long)kons, (unsigned long long)frames);
    }

    // no audio device: the timer thread keeps the SPU clock going, so a stream still advances
    g_run = false;
    audio.join();
    {
        c.add(1, {0x2001, (uint16_t)(0 | (1 << 8)), 0x3fff, 0, 0x1000, 0, 0});
        st = flush(c);
        uint64_t f0 = haven_spu::spu().renderedFrames.load();
        uint32_t spu0 = 0, spuN = 0;
        for (int i = 0; i < 120; ++i)
        {
            frame();
            uint16_t ack = st.iopRequestLoad >= 0 ? (uint16_t)st.iopRequestLoad : 0xFFFF;
            st = flush(c, ack);
            if (st.n) { if (!spu0) spu0 = st.s[0].poff; spuN = st.s[0].poff; }
        }
        uint64_t f1 = haven_spu::spu().renderedFrames.load();
        printf("  without a device: %llu frames advanced, stream play offset %u -> %u\n", (unsigned long long)(f1 - f0), spu0, spuN);
        check(f1 - f0 > 48000u && spuN > spu0, "no audio device: SPU clock and streams keep running");
        c.add(5, {1});
        flush(c);
    }
    if (argc > 2) writeWav(argv[2]);
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
