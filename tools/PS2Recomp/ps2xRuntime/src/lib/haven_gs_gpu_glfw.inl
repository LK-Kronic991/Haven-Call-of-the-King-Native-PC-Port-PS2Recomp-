// haven-local: gives the GS thread an OpenGL 4.3 context for the GPU renderer (default ON; PS2X_GS_GPU=0 disables).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
// Shares the OpenGL object namespace with raylib's main window context so CaptureFrame decodes directly into
// a triple-buffered GPU GL_TEXTURE_2D that raylib draws with ZERO CPU readback and ZERO UpdateTexture PCIe upload.
extern "C"
{
    struct GLFWwindow;
    struct GLFWmonitor;
    void glfwDefaultWindowHints(void);
    void glfwWindowHint(int hint, int value);
    GLFWwindow *glfwGetCurrentContext(void);
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, GLFWmonitor *monitor, GLFWwindow *share);
    void glfwMakeContextCurrent(GLFWwindow *window);
    void *glfwGetProcAddress(const char *name);
    void glfwSwapInterval(int interval);
    void glfwGetFramebufferSize(GLFWwindow *window, int *width, int *height);
}

static int havenWantedInterval = 1;
extern "C" void havenSetSwapInterval(int interval)
{
    havenWantedInterval = interval;
    glfwSwapInterval(havenGfxSettings().hdrActive.load(std::memory_order_relaxed) ? 0 : interval);
}

// HDR output (patch 52, haven_hdr.cpp). While it is live the HDR swap chain waits for the screen, the OpenGL window does not.
#include "haven_hdr.h"
void havenAcquireHudMask(unsigned int &outTex, float (&outRect)[4], bool &outWorld);

static bool havenHdrFrameBegin(void *nativeWindow) // right after BeginDrawing
{
    auto &s = havenGfxSettings();
    const bool want = s.hdrMode.load(std::memory_order_relaxed) != 0, was = s.hdrActive.load(std::memory_order_relaxed) != 0;
    if (!want && !was)
        return false;
    int w = 0, h = 0;
    if (GLFWwindow *window = glfwGetCurrentContext())
        glfwGetFramebufferSize(window, &w, &h);
    const bool live = havenHdrBegin(nativeWindow, [](const char *name) -> void * { return glfwGetProcAddress(name); }, want, w, h);
    if (live != was)
    {
        s.hdrActive.store(live ? 1 : 0, std::memory_order_relaxed);
        glfwSwapInterval(live ? 0 : havenWantedInterval);
    }
    return live;
}

static void havenHdrFrameEnd(float left, float top, float right, float bottom) // after the overlays, before EndDrawing
{
    const auto &s = havenGfxSettings();
    HavenHdrPicture p;
    havenAcquireHudMask(p.hudTex, p.hudRect, p.world);
    p.dst[0] = left;
    p.dst[1] = top;
    p.dst[2] = right;
    p.dst[3] = bottom;
    HavenHdrLook look;
    look.strength = s.hdrHighlights.load(std::memory_order_relaxed);
    look.paper = s.hdrPaperWhite.load(std::memory_order_relaxed);
    look.peak = s.hdrPeak.load(std::memory_order_relaxed);
    look.vivid = s.hdrVivid.load(std::memory_order_relaxed) != 0;
    havenHdrPresent(p, look, havenWantedInterval);
}

#include "haven_frame_gen.inl"

void havenSetDirectPresentEnabled(bool enabled);
bool havenAcquireDirectPresent(unsigned int &outTexId, uint32_t &outWidth, uint32_t &outHeight,
                               void (*waitSyncFn)(void *, unsigned int, uint64_t));
bool havenAcquireDirectPresentPair(unsigned int &outCurTexId, unsigned int &outPrevTexId,
                                   uint32_t &outWidth, uint32_t &outHeight, uint64_t &outSeq,
                                   std::chrono::steady_clock::time_point &outPubTime, uint64_t previous,
                                   void (*waitSyncFn)(void *, unsigned int, uint64_t));

// Frame lock. The game's vblank runs on the PC clock (60.0 Hz) and the window on the monitor's refresh (59.9x), so the
// moment a picture is finished slides slowly past the moment the window picks one up. While the two coincide, a
// picture that is a little late is missed: one is shown twice and the next one skipped (stutter for seconds at a time,
// with every fps counter at 60). On a ~60 Hz screen the vblank is therefore steered (at most 0.15 ms per frame) until
// pictures are finished half a refresh before they are picked up. PS2X_FRAME_LOCK=0 turns it off;
// PS2X_FRAME_LOCK_TARGET=<ms before pickup> picks another distance (0 = the worst case, for testing).
std::atomic<int64_t> g_havenVblankNudgeNs{0}; // added to every vblank period by EeScheduler (patch 46)

static bool havenWaitForFreshFrame = false;
static void havenFrameLock(std::chrono::steady_clock::time_point grab, std::chrono::steady_clock::time_point published, uint64_t seq)
{
    static const bool enabled = []
    { const char *e = std::getenv("PS2X_FRAME_LOCK"); return !(e && e[0] == '0'); }();
    static const double target = []
    { const char *e = std::getenv("PS2X_FRAME_LOCK_TARGET"); return e ? std::atof(e) : 16.667 * 0.5; }();
    static const bool log = std::getenv("PS2X_PERF_LOG") != nullptr;
    static auto lastGrab = grab, lastReport = grab;
    static uint64_t lastSeq = seq;
    static double hostMs = 0.0, c = 0.0, s = 0.0;
    static int shown = 0, repeats = 0, skips = 0, late = 0;
    static double minMargin = 1e9, maxMargin = 0.0, maxGap = 0.0;

    const double gap = std::chrono::duration<double, std::milli>(grab - lastGrab).count();
    const double margin = std::chrono::duration<double, std::milli>(grab - published).count();
    lastGrab = grab;
    const uint64_t advanced = seq - lastSeq;
    lastSeq = seq;
    if (gap > 4.0 && gap < 34.0)
        hostMs = hostMs == 0.0 ? gap : hostMs + (gap - hostMs) * 0.02;

    constexpr double kPeriod = 16.667, kTau = 6.283185307179586;
    const bool sixty = hostMs > 16.2 && hostMs < 17.1 && havenGfxSettings().frameGenMode.load(std::memory_order_relaxed) == 0;
    havenWaitForFreshFrame = enabled && sixty;
    int64_t nudge = 0;
    if (margin < 100.0)
    {
        // Circular average: 0.5 ms and 16 ms are neighbours here, not opposites.
        const double a = margin / kPeriod * kTau;
        c += (std::cos(a) - c) * 0.05;
        s += (std::sin(a) - s) * 0.05;
        if (enabled && sixty)
        {
            const double off = std::remainder(std::atan2(s, c) / kTau * kPeriod - target, kPeriod); // shortest way round
            nudge = static_cast<int64_t>(std::clamp(off * 0.02, -0.15, 0.15) * 1e6);
        }
    }
    g_havenVblankNudgeNs.store(nudge, std::memory_order_relaxed);

    if (!log)
        return;
    ++shown;
    repeats += advanced == 0u;
    skips += advanced > 1u ? static_cast<int>(std::min<uint64_t>(advanced - 1u, 1000u)) : 0;
    late += gap > 25.0;
    minMargin = std::min(minMargin, margin);
    maxMargin = std::max(maxMargin, margin);
    maxGap = std::max(maxGap, gap);
    if (grab - lastReport >= std::chrono::seconds(5))
    {
        std::fprintf(stderr, "[haven-pace] %d shown: %d repeated, %d skipped, %d late refreshes (longest %.1f ms) | refresh %.3f ms | "
                             "picture ready %.1f-%.1f ms before pickup | lock %s, %+lld us\n",
                     shown, repeats, skips, late, maxGap, std::chrono::duration<double, std::milli>(grab - lastReport).count() / shown,
                     minMargin, maxMargin, !enabled ? "off" : sixty ? "on" : "idle (screen not 60 Hz)", static_cast<long long>(nudge / 1000));
        lastReport = grab;
        shown = repeats = skips = late = 0;
        minMargin = 1e9;
        maxMargin = maxGap = 0.0;
    }
}

static void havenMainWaitSync(void *fence, unsigned int flags, uint64_t timeout)
{
#ifdef _WIN32
    using PfnWaitSync = void(__stdcall *)(void *, unsigned int, uint64_t);
#else
    using PfnWaitSync = void (*)(void *, unsigned int, uint64_t);
#endif
    static PfnWaitSync s_waitSync = reinterpret_cast<PfnWaitSync>(glfwGetProcAddress("glWaitSync"));
    if (s_waitSync && fence)
        s_waitSync(fence, flags, timeout);
}

bool havenTryDirectPresent(unsigned int &texId, uint32_t &outWidth, uint32_t &outHeight)
{
    unsigned int curTex = 0, prevTex = 0;
    uint32_t w = 0, h = 0;
    uint64_t seq = 0;
    std::chrono::steady_clock::time_point published{};
    static uint64_t previous = 0;
    if (!havenAcquireDirectPresentPair(curTex, prevTex, w, h, seq, published,
                                       havenWaitForFreshFrame ? previous : 0, havenMainWaitSync))
        return false;
    previous = seq;
    havenFrameLock(std::chrono::steady_clock::now(), published, seq);
    texId = HavenFrameGenNS::state().run(
        [](const char *name) -> void * { return glfwGetProcAddress(name); },
        curTex, prevTex, w, h, seq);
    outWidth = w;
    outHeight = h;
    return true;
}

static void havenSetupGpu(GSCpuBackend &backend)
{
    const char *setting = std::getenv("PS2X_GS_GPU");
    if (setting && setting[0] == '0')
        return;
    const char *dpEnv = std::getenv("PS2X_DIRECT_PRESENT");
    const bool wantDirect = !(dpEnv && dpEnv[0] == '0');
    GLFWwindow *mainWin = wantDirect ? glfwGetCurrentContext() : nullptr;

    constexpr int kVisible = 0x00020004, kClientApi = 0x00022001, kOpenGlApi = 0x00030001, kMajor = 0x00022002,
                  kMinor = 0x00022003, kForward = 0x00022006, kProfile = 0x00022008, kCore = 0x00032001;
    GLFWwindow *window = nullptr;
    bool shared = false;
    if (mainWin)
    {
        glfwDefaultWindowHints();
        glfwWindowHint(kVisible, 0);
        glfwWindowHint(kClientApi, kOpenGlApi);
        glfwWindowHint(kMajor, 4);
        glfwWindowHint(kMinor, 3);
        glfwWindowHint(kProfile, kCore);
        glfwWindowHint(kForward, 1);
        window = glfwCreateWindow(1, 1, "Haven GS", nullptr, mainWin);
        if (!window)
        {
            // Compatibility profile fallback for context sharing with raylib
            glfwDefaultWindowHints();
            glfwWindowHint(kVisible, 0);
            glfwWindowHint(kClientApi, kOpenGlApi);
            glfwWindowHint(kMajor, 4);
            glfwWindowHint(kMinor, 3);
            window = glfwCreateWindow(1, 1, "Haven GS", nullptr, mainWin);
        }
        shared = (window != nullptr);
    }
    if (!window)
    {
        glfwDefaultWindowHints();
        glfwWindowHint(kVisible, 0);
        glfwWindowHint(kClientApi, kOpenGlApi);
        glfwWindowHint(kMajor, 4);
        glfwWindowHint(kMinor, 3);
        glfwWindowHint(kProfile, kCore);
        glfwWindowHint(kForward, 1);
        window = glfwCreateWindow(1, 1, "Haven GS", nullptr, nullptr);
    }
    glfwDefaultWindowHints();
    if (!window)
    {
        std::cerr << "[haven-gpu] no OpenGL 4.3 context available; drawing on the CPU" << std::endl;
        return;
    }
    havenSetDirectPresentEnabled(shared);
    backend.HavenEnableGpu([window]()
                           {
                               glfwMakeContextCurrent(window);
                               return true;
                           },
                           [](const char *name) -> void * { return glfwGetProcAddress(name); });
    std::cerr << "[haven-gpu] GPU renderer enabled" << (shared ? " (direct zero-readback GL presentation)" : " (async PBO presentation)") << std::endl;
}
