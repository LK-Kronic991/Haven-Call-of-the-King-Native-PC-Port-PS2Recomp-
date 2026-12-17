// haven-local test harness: runs the same GS command stream through the CPU backend and the GPU backend
// (headless EGL) and compares local memory.
//   replay synth <seed> <ops>          random commands
//   replay file <gs_record_N.bin> [outdir]  a recording made with F9 in the game
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "runtime/gs/ps2_gs_common.h"
#include "haven_gs_addr.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
typedef void *EGLDisplay;
typedef void *EGLContext;
typedef int EGLint;
typedef unsigned EGLBoolean;
typedef unsigned EGLenum;
#endif

std::atomic<int> g_havenVu1Capture{0}; // defined by the VU1 engine in the game
static void *(*s_getProc)(const char *) = nullptr;

#ifdef _WIN32
static HWND s_hwnd = nullptr;
static HDC s_hdc = nullptr;
static HGLRC s_hglrc = nullptr;
static HMODULE s_opengl32 = nullptr;

static void *winGetProc(const char *name)
{
    void *p = reinterpret_cast<void *>(wglGetProcAddress(name));
    if (!p || p == reinterpret_cast<void *>(1) || p == reinterpret_cast<void *>(2) ||
        p == reinterpret_cast<void *>(3) || p == reinterpret_cast<void *>(-1))
        p = reinterpret_cast<void *>(GetProcAddress(s_opengl32, name));
    return p;
}

static bool makeGlCurrent()
{
    return wglMakeCurrent(s_hdc, s_hglrc) != FALSE;
}

static bool makeEgl()
{
    s_opengl32 = LoadLibraryA("opengl32.dll");
    if (!s_opengl32)
        return false;
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "HavenReplayGL";
    RegisterClassA(&wc);
    s_hwnd = CreateWindowA("HavenReplayGL", "HavenReplayGL", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    if (!s_hwnd)
        return false;
    s_hdc = GetDC(s_hwnd);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(s_hdc, &pfd);
    if (!pf || !SetPixelFormat(s_hdc, pf, &pfd))
        return false;
    HGLRC tmp = wglCreateContext(s_hdc);
    if (!tmp || !wglMakeCurrent(s_hdc, tmp))
        return false;
    typedef HGLRC(WINAPI * PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC, HGLRC, const int *);
    auto createAttribs = reinterpret_cast<PFNWGLCREATECONTEXTATTRIBSARBPROC>(wglGetProcAddress("wglCreateContextAttribsARB"));
    if (createAttribs)
    {
        const int attribs[] = {
            0x2091, 4,          // WGL_CONTEXT_MAJOR_VERSION_ARB
            0x2092, 3,          // WGL_CONTEXT_MINOR_VERSION_ARB
            0x9126, 0x00000001, // WGL_CONTEXT_PROFILE_MASK_ARB = CORE
            0};
        s_hglrc = createAttribs(s_hdc, nullptr, attribs);
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(tmp);
    }
    else
    {
        wglMakeCurrent(nullptr, nullptr);
        s_hglrc = tmp;
    }
    s_getProc = winGetProc;
    return s_hglrc != nullptr;
}
#else
static EGLBoolean (*s_makeCurrent)(EGLDisplay, void *, void *, EGLContext) = nullptr;
static EGLDisplay s_display = nullptr;
static EGLContext s_context = nullptr;

static bool makeGlCurrent()
{
    return s_makeCurrent(s_display, nullptr, nullptr, s_context) != 0;
}

static bool makeEgl()
{
    void *lib = dlopen("libEGL.so.1", RTLD_NOW);
    if (!lib)
        return false;
    s_getProc = (void *(*)(const char *))dlsym(lib, "eglGetProcAddress");
    auto getPlatformDisplay = (EGLDisplay(*)(EGLenum, void *, const intptr_t *))s_getProc("eglGetPlatformDisplay");
    auto init = (EGLBoolean(*)(EGLDisplay, EGLint *, EGLint *))dlsym(lib, "eglInitialize");
    auto bindApi = (EGLBoolean(*)(EGLenum))dlsym(lib, "eglBindAPI");
    auto createCtx = (EGLContext(*)(EGLDisplay, void *, EGLContext, const EGLint *))dlsym(lib, "eglCreateContext");
    s_makeCurrent = (EGLBoolean(*)(EGLDisplay, void *, void *, EGLContext))dlsym(lib, "eglMakeCurrent");
    s_display = getPlatformDisplay(0x31DD, nullptr, nullptr);
    EGLint maj, min;
    if (!init(s_display, &maj, &min))
        return false;
    bindApi(0x30A2);
    const EGLint attrs[] = {0x3098, 4, 0x30FB, 3, 0x30FD, 1, 0x3038};
    s_context = createCtx(s_display, nullptr, nullptr, attrs);
    return s_context != nullptr;
}
#endif

struct Pair
{
    std::vector<uint8_t> vramCpu, vramGpu;
    GSCpuBackend cpu, gpu;
    bool runCpu = true;
    explicit Pair(const std::vector<uint8_t> &initial) : vramCpu(initial), vramGpu(initial)
    {
        runCpu = !(std::getenv("GPUONLY") && std::getenv("GPUONLY")[0] != '0');
        gpu.HavenEnableGpu([]() { return makeGlCurrent(); }, s_getProc);
        gpu.SetAsync(true);
        if (runCpu)
            cpu.Initialize(vramCpu.data(), static_cast<uint32_t>(vramCpu.size()));
        gpu.Initialize(vramGpu.data(), static_cast<uint32_t>(vramGpu.size()));
    }
    template <typename F>
    void both(F &&f)
    {
        if (runCpu)
            f(cpu);
        f(gpu);
    }
};

static uint64_t s_checks = 0, s_badChecks = 0;

// Compares; prints a summary of the differing words.
static bool compare(Pair &p, const char *label, bool verbose = true)
{
    std::vector<uint8_t> a, b;
    p.cpu.SnapshotVram(a);
    p.gpu.SnapshotVram(b);
    ++s_checks;
    if (a.size() != b.size())
    {
        std::printf("%s: size mismatch\n", label);
        return false;
    }
    uint32_t words = 0, first = UINT32_MAX;
    uint32_t pages[512] = {};
    for (size_t i = 0; i < a.size(); i += 4)
        if (std::memcmp(&a[i], &b[i], 4) != 0)
        {
            ++words;
            if (first == UINT32_MAX)
                first = static_cast<uint32_t>(i);
            pages[i / 8192]++;
        }
    if (words == 0)
        return true;
    ++s_badChecks;
    if (verbose)
    {
        uint32_t ca, cb;
        std::memcpy(&ca, &a[first], 4);
        std::memcpy(&cb, &b[first], 4);
        std::printf("%s: %u words differ, first at byte 0x%x (block %u) cpu=%08x gpu=%08x; pages:", label, words, first, first / 256, ca, cb);
        int shown = 0;
        for (int i = 0; i < 512 && shown < 8; ++i)
            if (pages[i])
            {
                std::printf(" %d(%u)", i, pages[i]);
                ++shown;
            }
        std::printf("\n");
    }
    return false;
}

// ---------------- synthetic commands ----------------
struct Synth
{
    std::mt19937 rng;
    explicit Synth(uint32_t seed) : rng(seed) {}
    uint32_t u(uint32_t n) { return n ? rng() % n : 0; }
    float f(float lo, float hi) { return lo + (hi - lo) * (rng() / 4294967296.0f); }
    bool chance(uint32_t pct) { return u(100) < pct; }
};

static const uint8_t kTexPsms[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_T8, GS_PSM_T4, GS_PSM_T8H, GS_PSM_T4HL, GS_PSM_T4HH};

static void synthUpload(Pair &p, Synth &s, uint32_t dbp, uint8_t psm, uint32_t w, uint32_t h, uint32_t dbw)
{
    GSTransferCommand tc{};
    tc.bitbltbuf.dbp = dbp;
    tc.bitbltbuf.dbw = static_cast<uint8_t>(dbw);
    tc.bitbltbuf.dpsm = psm;
    tc.trxreg.rrw = static_cast<uint16_t>(w);
    tc.trxreg.rrh = static_cast<uint16_t>(h);
    tc.direction = 0;
    if (s.chance(50)) // placed inside a bigger buffer (all memory formats, as uploads see them)
    {
        tc.trxpos.dsax = static_cast<uint16_t>(s.u(70));
        tc.trxpos.dsay = static_cast<uint16_t>(s.u(70));
        static const uint8_t kAll[] = {GS_PSM_CT32, GS_PSM_CT24, GS_PSM_CT16, GS_PSM_CT16S, GS_PSM_T8, GS_PSM_T4, GS_PSM_T8H,
                                       GS_PSM_T4HL, GS_PSM_T4HH, GS_PSM_Z32, GS_PSM_Z24, GS_PSM_Z16, GS_PSM_Z16S};
        if (s.chance(30))
            tc.bitbltbuf.dpsm = psm = kAll[s.u(sizeof(kAll))];
    }
    const uint32_t bits = GSInternal::bitsPerPixel(psm) == 32 && (psm == GS_PSM_CT24 || psm == GS_PSM_Z24) ? 24 : GSInternal::bitsPerPixel(psm);
    const size_t bytes = (static_cast<size_t>(w) * h * bits + 7) / 8;
    std::vector<uint8_t> data(bytes);
    for (auto &b : data)
        b = static_cast<uint8_t>(s.u(256));
    p.both([&](GSCpuBackend &b) { b.BeginTransfer(tc); });
    // in a few packets, at odd sizes
    size_t off = 0;
    while (off < data.size())
    {
        size_t n = std::min<size_t>(data.size() - off, 16 + s.u(3000));
        p.both([&](GSCpuBackend &b) { b.UploadImage(data.data() + off, static_cast<uint32_t>(n)); });
        off += n;
    }
}

static GSDrawState synthState(Synth &s, bool textured)
{
    GSDrawState st{};
    auto &c = st.context;
    const int target = s.u(3);
    c.frame.fbp = 0;
    c.frame.fbw = 10;
    c.frame.psm = target == 0 ? GS_PSM_CT32 : target == 1 ? GS_PSM_CT24 : GS_PSM_CT16;
    if (s.chance(10))
        c.frame.fbmsk = s.chance(50) ? 0xFF000000u : s.rng();
    c.scissor = {static_cast<uint16_t>(s.u(40)), static_cast<uint16_t>(600 + s.u(39)), static_cast<uint16_t>(s.u(40)), static_cast<uint16_t>(400 + s.u(47))};
    c.zbuf.zbp = 150;
    const int z = s.u(3);
    c.zbuf.psm = z == 0 ? GS_PSM_Z32 : z == 1 ? GS_PSM_Z24 : GS_PSM_Z16;
    if (c.frame.psm == GS_PSM_CT16)
        c.zbuf.psm = GS_PSM_Z16;
    c.zbuf.zmask = s.chance(20);
    uint64_t test = 0;
    if (s.chance(40))
        test |= 1 | (static_cast<uint64_t>(s.u(8)) << 1) | (static_cast<uint64_t>(s.u(256)) << 4) | (static_cast<uint64_t>(s.u(4)) << 12);
    if (s.chance(10))
        test |= (1ull << 14) | (static_cast<uint64_t>(s.u(2)) << 15);
    test |= 1ull << 16;
    test |= static_cast<uint64_t>(1 + s.u(3)) << 17;
    c.test = test;
    c.alpha = s.u(256) | (static_cast<uint64_t>(s.u(256)) << 32);
    c.fba = s.chance(10) ? 1 : 0;
    c.xyoffset = {static_cast<uint16_t>(s.u(2) * 16 * 100), static_cast<uint16_t>(s.u(2) * 16 * 100)};
    st.prim.iip = s.chance(60);
    st.prim.abe = s.chance(40);
    st.prim.fge = s.chance(15);
    st.pabe = s.chance(10);
    st.fogR = s.u(256);
    st.fogG = s.u(256);
    st.fogB = s.u(256);
    if (textured)
    {
        st.prim.tme = true;
        st.prim.fst = s.chance(50);
        auto &t = c.tex0;
        t.psm = kTexPsms[s.u(sizeof(kTexPsms))];
        t.tbp0 = 10240 + s.u(8) * 512;
        t.tbw = static_cast<uint8_t>(1 + s.u(4));
        t.tw = static_cast<uint8_t>(4 + s.u(5));
        t.th = static_cast<uint8_t>(4 + s.u(5));
        t.tcc = s.u(2);
        t.tfx = s.u(4);
        t.cpsm = s.chance(50) ? GS_PSM_CT32 : GS_PSM_CT16;
        t.csm = 0;
        t.csa = s.u(16);
        st.textureWidth = static_cast<uint16_t>(1u << t.tw);
        st.textureHeight = static_cast<uint16_t>(1u << t.th);
        c.clamp = s.u(16) | (static_cast<uint64_t>(s.u(64)) << 4) | (static_cast<uint64_t>(s.u(64)) << 14) |
                  (static_cast<uint64_t>(s.u(64)) << 24) | (static_cast<uint64_t>(s.u(64)) << 34);
        st.linearFilter = s.chance(40);
        st.texa = {static_cast<uint8_t>(s.u(256)), s.chance(50), static_cast<uint8_t>(s.u(256))};
        static const int feedback = std::getenv("FEEDBACK") ? std::atoi(std::getenv("FEEDBACK")) : 0;
        if (feedback && s.chance(feedback))
        {
            static const int kmin = std::getenv("KMIN") ? std::atoi(std::getenv("KMIN")) : 0;
            const int kind = kmin + s.u(3 - kmin);
            if (kind == 0) // sample the main frame (self-feedback when drawing to it)
            {
                t.tbp0 = 0; t.tbw = 10; t.psm = c.frame.psm == GS_PSM_CT16 ? GS_PSM_CT16 : GS_PSM_CT32; t.tw = 10; t.th = 9;
            }
            else if (kind == 1) // draw into the side target from the main frame
            {
                t.tbp0 = 0; t.tbw = 10; t.psm = GS_PSM_CT32; t.tw = 10; t.th = 9;
                c.frame.fbp = 450; c.frame.fbw = 4; c.frame.psm = GS_PSM_CT32;
                c.scissor = {0, 255, 0, 255};
                c.test &= ~(3ull << 17); c.test |= 1ull << 17; // no depth
                c.zbuf.zmask = true;
            }
            else // sample the side target
            {
                t.tbp0 = 450 * 32; t.tbw = 4; t.psm = GS_PSM_CT32; t.tw = 8; t.th = 8;
            }
            st.textureWidth = static_cast<uint16_t>(1u << t.tw);
            st.textureHeight = static_cast<uint16_t>(1u << t.th);
        }
    }
    return st;
}

static void synthVertex(Synth &s, GSVertex &v, const GSDrawState &st)
{
    const float ox = (st.context.xyoffset.ofx >> 4), oy = (st.context.xyoffset.ofy >> 4);
    v.x = ox + s.f(-40.0f, 680.0f);
    v.y = oy + s.f(-40.0f, 490.0f);
    if (s.chance(50))
    {
        v.x = std::floor(v.x * 16.0f) / 16.0f;
        v.y = std::floor(v.y * 16.0f) / 16.0f;
    }
    v.z = std::floor(s.f(0.0f, 16777215.0f));
    if (st.context.zbuf.psm == GS_PSM_Z16)
        v.z = std::floor(s.f(0.0f, 65535.0f));
    v.r = s.u(256);
    v.g = s.u(256);
    v.b = s.u(256);
    v.a = s.u(256);
    v.q = s.f(0.5f, 2.0f);
    v.s = s.f(-0.5f, 1.5f) * v.q;
    v.t = s.f(-0.5f, 1.5f) * v.q;
    v.u = static_cast<uint16_t>(s.u(16 * 300));
    v.v = static_cast<uint16_t>(s.u(16 * 300));
    v.fog = s.u(256);
}

static void synthPrim(Pair &p, Synth &s)
{
    GSPrimitiveBatch b{};
    b.state = synthState(s, s.chance(60));
    const uint32_t r = s.u(100);
    b.state.prim.type = r < 45 ? GS_PRIM_TRIANGLE : r < 85 ? GS_PRIM_SPRITE : r < 93 ? GS_PRIM_LINE : GS_PRIM_POINT;
    b.vertexCount = b.state.prim.type == GS_PRIM_TRIANGLE ? 3 : b.state.prim.type == GS_PRIM_POINT ? 1 : 2;
    for (int i = 0; i < 3; ++i)
        synthVertex(s, b.vertices[i], b.state);
    if (b.state.prim.type == GS_PRIM_TRIANGLE && s.chance(70))
    {
        // smaller triangles, like a mesh
        for (int i = 1; i < 3; ++i)
        {
            b.vertices[i].x = b.vertices[0].x + s.f(-60.0f, 60.0f);
            b.vertices[i].y = b.vertices[0].y + s.f(-60.0f, 60.0f);
        }
    }
    p.both([&](GSCpuBackend &be) { be.Submit(b); });
}

static int runSynth(uint32_t seed, uint32_t ops)
{
    Synth s(seed);
    std::vector<uint8_t> initial(GSMem::MEMORY_SIZE);
    for (auto &b : initial)
        b = static_cast<uint8_t>(s.u(256));
    Pair p(initial);
    // textures
    for (int i = 0; i < 8; ++i)
        synthUpload(p, s, 10240 + i * 512, kTexPsms[s.u(sizeof(kTexPsms))], 256, 256, 4);
    int bad = 0;
    for (uint32_t op = 0; op < ops; ++op)
    {
        const uint32_t r = s.u(1000);
        if (r < 900)
            synthPrim(p, s);
        else if (r < 940)
        {
            GSTex0Reg t{};
            t.psm = s.chance(50) ? GS_PSM_T8 : GS_PSM_T4;
            t.cpsm = s.chance(50) ? GS_PSM_CT32 : GS_PSM_CT16;
            t.cbp = 14000 + s.u(64) * 4;
            t.csm = 0;
            t.csa = s.u(32);
            t.cld = 1;
            GSTexClutReg tc{};
            p.both([&](GSCpuBackend &b) { b.LoadClut(t, tc); });
        }
        else if (r < 960)
            synthUpload(p, s, 10240 + s.u(8) * 512, kTexPsms[s.u(sizeof(kTexPsms))], 8 + s.u(120), 8 + s.u(120), 4);
        else if (r < 970)
            p.both([&](GSCpuBackend &b) { b.TextureFlush(); });
        else if (r < 980)
        {
            GSContext c{};
            c.frame.fbp = 0;
            c.frame.fbw = 10;
            c.frame.psm = s.chance(50) ? GS_PSM_CT32 : GS_PSM_CT16;
            c.scissor = {static_cast<uint16_t>(s.u(100)), static_cast<uint16_t>(300 + s.u(339)), static_cast<uint16_t>(s.u(100)), static_cast<uint16_t>(300 + s.u(147))};
            c.frame.fbmsk = s.chance(20) ? 0x00FF00FFu : 0u;
            const uint32_t rgba = s.rng();
            p.both([&](GSCpuBackend &b) { b.ClearFramebuffer(c, rgba); });
        }
        else if (r < 990)
        {
            GSTransferCommand tc{};
            tc.bitbltbuf.sbp = 10240 + s.u(8) * 512;
            tc.bitbltbuf.sbw = 4;
            tc.bitbltbuf.spsm = s.chance(50) ? GS_PSM_CT32 : GS_PSM_CT16;
            tc.bitbltbuf.dbp = 10240 + s.u(8) * 512;
            tc.bitbltbuf.dbw = 4;
            tc.bitbltbuf.dpsm = tc.bitbltbuf.spsm;
            tc.trxpos = {static_cast<uint16_t>(s.u(64)), static_cast<uint16_t>(s.u(64)), static_cast<uint16_t>(s.u(64)), static_cast<uint16_t>(s.u(64)), static_cast<uint8_t>(s.u(4))};
            tc.trxreg = {static_cast<uint16_t>(1 + s.u(100)), static_cast<uint16_t>(1 + s.u(100))};
            tc.direction = 2;
            p.both([&](GSCpuBackend &b) { b.BeginTransfer(tc); });
        }
        else
        {
            const uint32_t x = s.u(640), y = s.u(448), v = s.rng();
            const uint8_t psm = kTexPsms[s.u(sizeof(kTexPsms))];
            p.both([&](GSCpuBackend &b) { b.WriteVram(psm, 10240, 4, x % 256, y % 256, v); });
        }
        static const uint32_t every = std::getenv("EVERY") ? std::atoi(std::getenv("EVERY")) : 500;
        if ((op + 1) % every == 0 || op + 1 == ops)
        {
            char label[64];
            std::snprintf(label, sizeof(label), "seed %u op %u", seed, op + 1);
            if (!compare(p, label))
            {
                ++bad;
                std::printf("  last op kind r=%u\n", r);
                if (std::getenv("STOP"))
                    break;
            }
        }
    }
    p.gpu.SetAsync(false);
    std::printf("seed %u: %s\n", seed, bad ? "MISMATCH" : "ok");
    return bad;
}

// ---------------- recordings ----------------
static int runFile(const char *path)
{
    FILE *f = std::fopen(path, "rb");
    if (!f)
    {
        std::printf("cannot open %s\n", path);
        return 2;
    }
    uint32_t header[8];
    if (std::fread(header, 4, 8, f) != 8 || header[0] != 0x52534748u)
    {
        std::printf("not a GS recording\n");
        return 2;
    }
    if (header[3] != sizeof(GSPrimitiveBatch) || header[4] != sizeof(GSTransferCommand) || header[5] != sizeof(GSContext) ||
        header[6] != sizeof(GSPresentationRequest) || header[7] != sizeof(GSTex0Reg))
    {
        std::printf("recording made with different structure sizes (prim %u vs %zu)\n", header[3], sizeof(GSPrimitiveBatch));
        return 2;
    }
    std::vector<uint8_t> vram(header[2]);
    uint16_t clut[512];
    uint32_t cbp[2];
    std::fread(vram.data(), 1, vram.size(), f);
    std::fread(clut, 2, 512, f);
    std::fread(cbp, 4, 2, f);
    Pair p(vram);
    p.both([&](GSCpuBackend &b) { b.HavenSetClutState(clut, cbp); });
    std::vector<uint8_t> payload;
    uint32_t frame = 0, records = 0;
    int bad = 0;
    const bool glCompare = std::getenv("GLCOMPARE") && std::getenv("GLCOMPARE")[0] != '0';
    const bool gpuOnly = std::getenv("GPUONLY") && std::getenv("GPUONLY")[0] != '0';
    const auto t0 = std::chrono::steady_clock::now();
    for (;;)
    {
        uint8_t kind;
        uint32_t size;
        if (std::fread(&kind, 1, 1, f) != 1 || std::fread(&size, 4, 1, f) != 1)
            break;
        payload.resize(size);
        if (size && std::fread(payload.data(), 1, size, f) != size)
            break;
        ++records;
        const uint8_t *d = payload.data();
        switch (kind)
        {
        case 1:
        {
            GSPrimitiveBatch b;
            std::memcpy(&b, d, sizeof(b));
            p.both([&](GSCpuBackend &be) { be.Submit(b); });
            break;
        }
        case 2:
        {
            GSTex0Reg t;
            GSTexClutReg c;
            std::memcpy(&t, d, sizeof(t));
            std::memcpy(&c, d + sizeof(t), sizeof(c));
            p.both([&](GSCpuBackend &be) { be.LoadClut(t, c); });
            break;
        }
        case 3:
        {
            GSTransferCommand t;
            std::memcpy(&t, d, sizeof(t));
            p.both([&](GSCpuBackend &be) { be.BeginTransfer(t); });
            break;
        }
        case 4:
            p.both([&](GSCpuBackend &be) { be.UploadImage(d, size); });
            break;
        case 5:
            p.both([&](GSCpuBackend &be) { be.TextureFlush(); });
            break;
        case 6:
        {
            GSContext c;
            uint32_t rgba;
            std::memcpy(&c, d, sizeof(c));
            std::memcpy(&rgba, d + sizeof(c), 4);
            p.both([&](GSCpuBackend &be) { be.ClearFramebuffer(c, rgba); });
            break;
        }
        case 7:
        {
            uint32_t a[6];
            std::memcpy(a, d, sizeof(a));
            p.both([&](GSCpuBackend &be) { be.WriteVram(a[0], a[1], a[2], a[3], a[4], a[5]); });
            break;
        }
        case 9: // haven-local: native VU1 strip (GSDrawState + HavenNativeVertex[])
        {
            if (size < sizeof(GSDrawState))
                break;
            GSDrawState st;
            std::memcpy(&st, d, sizeof(st));
            const uint32_t n = static_cast<uint32_t>((size - sizeof(st)) / sizeof(HavenNativeVertex));
            std::vector<HavenNativeVertex> v(n);
            if (n)
                std::memcpy(v.data(), d + sizeof(st), n * sizeof(HavenNativeVertex));
            p.both([&](GSCpuBackend &be) { be.SubmitNativeStrip(st, v.data(), n); });
            break;
        }
        case 8:
        {
            GSPresentationRequest req{};
            std::memcpy(&req, d, std::min<size_t>(sizeof(req), size));
            if (std::getenv("DUMPDIR"))
            {
                PresentationFrame pf = gpuOnly ? p.gpu.Present(req) : p.cpu.Present(req);
                if (pf)
                {
                    char name[512];
                    std::snprintf(name, sizeof(name), "%s/frame_%03u.ppm", std::getenv("DUMPDIR"), frame + 1);
                    FILE *o = std::fopen(name, "wb");
                    std::fprintf(o, "P6 %u %u 255\n", pf.width, pf.height);
                    for (size_t i = 0; i < size_t(pf.width) * pf.height; ++i)
                        std::fwrite(&pf.pixels[i * 4], 1, 3, o);
                    std::fclose(o);
                }
                if (std::getenv("NOCOMPARE"))
                {
                    ++frame;
                    break;
                }
            }
            ++frame;
            if (gpuOnly)
            {
                std::vector<uint8_t> tmp;
                p.gpu.SnapshotVram(tmp);
                break;
            }
            if (glCompare)
            {
                std::vector<uint8_t> tmp;
                p.gpu.SnapshotVram(tmp);
                PresentationFrame pa = p.cpu.Present(req);
                PresentationFrame pb = p.gpu.Present(req);
                if (!pa || !pb || pa.width != pb.width || pa.height != pb.height)
                {
                    std::printf("frame %u: present mismatch (%ux%u vs %ux%u)\n", frame, pa.width, pa.height, pb.width, pb.height);
                    ++bad;
                }
                else
                {
                    const size_t n = size_t(pa.width) * pa.height;
                    size_t within8 = 0, exact = 0;
                    double sumAbs = 0.0;
                    int maxDiff = 0;
                    for (size_t i = 0; i < n; ++i)
                    {
                        int dr = std::abs(int(pa.pixels[i * 4 + 0]) - int(pb.pixels[i * 4 + 0]));
                        int dg = std::abs(int(pa.pixels[i * 4 + 1]) - int(pb.pixels[i * 4 + 1]));
                        int db = std::abs(int(pa.pixels[i * 4 + 2]) - int(pb.pixels[i * 4 + 2]));
                        int dm = std::max(dr, std::max(dg, db));
                        if (dm == 0) ++exact;
                        if (dm <= 8) ++within8;
                        if (dm > maxDiff) maxDiff = dm;
                        sumAbs += (dr + dg + db) / 3.0;
                    }
                    std::printf("frame %u (%ux%u): exact=%.2f%% within8=%.2f%% meanAbsRGB=%.3f maxDiff=%d\n",
                                frame, pa.width, pa.height, 100.0 * exact / n, 100.0 * within8 / n, sumAbs / n, maxDiff);
                    if (100.0 * within8 / n < 99.0)
                        ++bad;
                }
                break;
            }
            char label[64];
            std::snprintf(label, sizeof(label), "frame %u (record %u)", frame, records);
            if (!compare(p, label))
                ++bad;
            break;
        }
        default:
            break;
        }
    }
    std::fclose(f);
    p.gpu.SetAsync(false);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%s: %u frames, %u records, %d frames differ (%.1f ms)\n", path, frame, records, bad, ms);
    return bad ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && std::string(argv[1]) == "datetest")
    {
        if (!makeEgl())
            return 2;
        std::vector<uint8_t> initial(GSMem::MEMORY_SIZE, 0);
        Pair p(initial);
        auto makeState = [&](bool date, bool datm, bool fba, uint32_t fbmsk, bool abe, uint8_t ate, uint8_t afail)
        {
            GSDrawState st{};
            auto &c = st.context;
            c.frame.fbp = 0; c.frame.fbw = 10; c.frame.psm = GS_PSM_CT32; c.frame.fbmsk = fbmsk;
            c.zbuf.zbp = 150; c.zbuf.psm = GS_PSM_Z24; c.zbuf.zmask = false;
            c.scissor = {0, 639, 0, 447};
            uint64_t test = (1ull << 16) | (2ull << 17); // ZTE=1, ZTST=GEQUAL
            if (ate)
                test |= 1ull | (5ull << 1) | (64ull << 4) | (static_cast<uint64_t>(afail) << 12); // GEQUAL 64
            if (date)
                test |= (1ull << 14) | (static_cast<uint64_t>(datm ? 1 : 0) << 15);
            c.test = test;
            c.fba = fba ? 1ull : 0ull;
            c.alpha = 0x44ull; // (Cs - Cd) * As + Cd
            st.prim.type = GS_PRIM_TRISTRIP;
            st.prim.iip = true;
            st.prim.abe = abe;
            return st;
        };
        auto quad = [](float x0, float y0, float x1, float y1, float z, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
        {
            uint32_t rgba = uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(a) << 24);
            std::vector<HavenNativeVertex> v(4);
            v[0] = {x0, y0, z, 0, 0, 1, rgba, 0, 0, 0, 0, 0};
            v[1] = {x1, y0, z, 0, 0, 1, rgba, 0, 0, 0, 0, 0};
            v[2] = {x0, y1, z, 0, 0, 1, rgba, 0, 0, 0, 0, 0};
            v[3] = {x1, y1, z, 0, 0, 1, rgba, 0, 0, 0, 0, 0};
            return v;
        };
        // 1. Background: left half alpha=0x20 (bit7=0), right half alpha=0x90 (bit7=1)
        {
            auto st = makeState(false, false, false, 0, false, 0, 0);
            auto qL = quad(0, 0, 320, 448, 1000, 40, 60, 80, 0x20);
            auto qR = quad(320, 0, 640, 448, 1000, 40, 60, 80, 0x90);
            p.both([&](GSCpuBackend &b) {
                b.SubmitNativeStrip(st, qL.data(), 4);
                b.SubmitNativeStrip(st, qR.data(), 4);
            });
        }
        // 2. DATE=1, DATM=0, colMaskA=0 (should only draw on left half)
        {
            auto st = makeState(true, false, false, 0xFF000000u, false, 0, 0);
            auto q = quad(100, 50, 540, 150, 2000, 200, 30, 30, 0x80);
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(st, q.data(), 4); });
        }
        // 3. DATE=1, DATM=1, colMaskA=0 (should only draw on right half)
        {
            auto st = makeState(true, true, false, 0xFF000000u, false, 0, 0);
            auto q = quad(100, 160, 540, 260, 2000, 30, 200, 30, 0x10);
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(st, q.data(), 4); });
        }
        // 4. DATE=1, DATM=0, FBA=1, colMaskA=1, ABE=1: two overlapping quads in ONE draw (single-pass DATE-once!)
        {
            auto st = makeState(true, false, true, 0u, true, 0, 0);
            st.prim.type = GS_PRIM_TRIANGLE;
            auto q1 = quad(50, 280, 400, 380, 3000, 240, 100, 20, 64);
            auto q2 = quad(150, 300, 450, 420, 3500, 20, 100, 240, 64);
            HavenNativeVertex tris[12] = {q1[0], q1[1], q1[2], q1[1], q1[3], q1[2], q2[0], q2[1], q2[2], q2[1], q2[3], q2[2]};
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(st, tris, 12); });
        }
        // 5. DATE=1, DATM=1, ATE=1, AFAIL=3 (RGB_ONLY), colMaskA=1 (writes on right half + newly FBA-marked region!)
        {
            auto st = makeState(true, true, false, 0u, false, 1, 3);
            auto q = quad(80, 320, 560, 410, 4000, 120, 40, 200, 30); // alpha 30 fails >=64 -> writes RGB only
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(st, q.data(), 4); });
        }
        std::vector<uint8_t> va, vb;
        p.cpu.SnapshotVram(va);
        p.gpu.SnapshotVram(vb);
        GSPresentationRequest req{};
        req.pmode = 1;
        req.dispfb1 = (10ull << 9); // fbp=0, fbw=10, CT32
        req.display1 = (639ull << 32) | (447ull << 44);
        PresentationFrame pa = p.cpu.Present(req);
        PresentationFrame pb = p.gpu.Present(req);
        int maxDiff = 0;
        size_t diffPx = 0;
        for (size_t i = 0; i < size_t(pa.width) * pa.height; ++i)
        {
            int d = std::max({std::abs(int(pa.pixels[i * 4 + 0]) - int(pb.pixels[i * 4 + 0])),
                              std::abs(int(pa.pixels[i * 4 + 1]) - int(pb.pixels[i * 4 + 1])),
                              std::abs(int(pa.pixels[i * 4 + 2]) - int(pb.pixels[i * 4 + 2]))});
            if (d > 1) ++diffPx;
            if (d > maxDiff) maxDiff = d;
        }
        p.gpu.SetAsync(false);
        std::printf("datetest (%ux%u): diffPx(>1)=%zu maxDiff=%d\n", pa.width, pa.height, diffPx, maxDiff);
        return diffPx == 0 ? 0 : 1;
    }
    if (argc >= 2 && std::string(argv[1]) == "rttest")
    {
        // haven-local: render-to-texture into a narrow target (fbw=2) with a scissor wider than the target
        // (the game leaves its 640-wide scissor), then sample it as a texture on the main frame buffer.
        if (!makeEgl())
            return 2;
        std::vector<uint8_t> initial(GSMem::MEMORY_SIZE, 0);
        uint32_t seed = 12345u;
        for (auto &b : initial) { seed = seed * 1664525u + 1013904223u; b = static_cast<uint8_t>(seed >> 24); }
        Pair p(initial);
        const uint32_t sx1 = argc > 2 ? static_cast<uint32_t>(std::atoi(argv[2])) : 639u;
        auto rtState = [&](uint32_t fbp)
        {
            GSDrawState st{};
            auto &c = st.context;
            c.frame.fbp = fbp; c.frame.fbw = 2; c.frame.psm = GS_PSM_CT32; c.frame.fbmsk = 0;
            c.zbuf.zbp = 300; c.zbuf.psm = GS_PSM_Z24; c.zbuf.zmask = true;
            c.scissor = {0, static_cast<uint16_t>(sx1), 0, 447};
            c.test = (1ull << 16) | (1ull << 17); // ZTE=1, ZTST=ALWAYS
            st.prim.type = GS_PRIM_TRISTRIP;
            st.prim.iip = true;
            return st;
        };
        auto quad = [](float x0, float y0, float x1, float y1, float z, uint32_t rgba)
        {
            std::vector<HavenNativeVertex> v(4);
            v[0] = {x0, y0, z, 0, 0, 1, rgba, 0, 0, 0, 0, 0};
            v[1] = {x1, y0, z, 1, 0, 1, rgba, 0, 0, 0, 0, 0};
            v[2] = {x0, y1, z, 0, 1, 1, rgba, 0, 0, 0, 0, 0};
            v[3] = {x1, y1, z, 1, 1, 1, rgba, 0, 0, 0, 0, 0};
            return v;
        };
        for (int frame = 0; frame < 3; ++frame)
        {
            // shadow target at page 200: clear, then a blob
            auto st = rtState(200);
            auto clr = quad(0, 0, 128, 128, 0, 0x80000000u | (frame * 40u));
            auto blob = quad(32 + frame * 4, 40, 96, 100 + frame * 8, 0, 0x80404040u + frame * 0x10u);
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(st, clr.data(), 4); b.SubmitNativeStrip(st, blob.data(), 4); });
            // main frame buffer at page 0 sampling it
            GSDrawState m{};
            auto &c = m.context;
            c.frame.fbp = 0; c.frame.fbw = 10; c.frame.psm = GS_PSM_CT32;
            c.zbuf.zbp = 150; c.zbuf.psm = GS_PSM_Z24; c.zbuf.zmask = true;
            c.scissor = {0, 639, 0, 447};
            c.test = (1ull << 16) | (1ull << 17);
            c.tex0.tbp0 = 200u * 32u; c.tex0.tbw = 2; c.tex0.psm = GS_PSM_CT32; c.tex0.tw = 7; c.tex0.th = 7; c.tex0.tcc = 1; c.tex0.tfx = 1;
            m.textureWidth = 128; m.textureHeight = 128;
            m.prim.type = GS_PRIM_TRISTRIP; m.prim.tme = true; m.prim.iip = true;
            auto q = quad(100, 100, 356, 356, 0, 0x80808080u);
            p.both([&](GSCpuBackend &b) { b.SubmitNativeStrip(m, q.data(), 4); });
            char label[64];
            std::snprintf(label, sizeof(label), "rttest frame %d (scissor x1 %u)", frame, sx1);
            compare(p, label);
        }
        p.gpu.SetAsync(false);
        return 0;
    }
    if (argc >= 2 && std::string(argv[1]) == "upbench")
    {
        // GS-thread cost of texture uploads on the GPU backend (set PS2X_GS_GPU_UPLOAD=0 for the old path)
        if (!makeEgl())
            return 2;
        Synth s(5);
        std::vector<uint8_t> initial(GSMem::MEMORY_SIZE, 0);
        Pair p(initial);
        std::vector<uint8_t> data(256 * 256 * 4);
        for (auto &b : data)
            b = static_cast<uint8_t>(s.u(256));
        std::vector<uint8_t> out;
        p.gpu.SnapshotVram(out);
        const auto t0 = std::chrono::steady_clock::now();
        uint64_t px = 0;
        for (int i = 0; i < 3000; ++i)
        {
            static const uint8_t psms[] = {GS_PSM_T8, GS_PSM_T4, GS_PSM_CT32, GS_PSM_CT16, GS_PSM_T8};
            const uint8_t psm = psms[i % 5];
            GSTransferCommand tc{};
            tc.bitbltbuf.dbp = 8192 + (i % 16) * 256;
            tc.bitbltbuf.dbw = 2;
            tc.bitbltbuf.dpsm = psm;
            tc.trxreg.rrw = 128;
            tc.trxreg.rrh = 128;
            tc.direction = 0;
            const size_t bytes = 128u * 128u * GSInternal::bitsPerPixel(psm) / 8u;
            p.gpu.BeginTransfer(tc);
            for (size_t off = 0; off < bytes; off += 2048)
                p.gpu.UploadImage(data.data() + off, static_cast<uint32_t>(std::min<size_t>(2048, bytes - off)));
            px += 128u * 128u;
        }
        p.gpu.SnapshotVram(out);
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("%.1f Mpixels in %.3f s = %.1f Mpixels/s\n", px / 1e6, secs, px / 1e6 / secs);
        return 0;
    }
    if (!makeEgl())
    {
        std::printf("no EGL\n");
        return 2;
    }
    if (argc >= 2 && std::string(argv[1]) == "synth")
    {
        const uint32_t seed = argc > 2 ? std::atoi(argv[2]) : 1;
        const uint32_t ops = argc > 3 ? std::atoi(argv[3]) : 3000;
        return runSynth(seed, ops);
    }
    if (argc >= 3 && std::string(argv[1]) == "file")
        return runFile(argv[2]);
    std::printf("usage: replay synth <seed> <ops> | replay file <recording>\n");
    return 2;
}
