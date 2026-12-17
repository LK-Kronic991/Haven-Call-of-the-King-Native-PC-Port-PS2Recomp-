// haven-local: GPU renderer for the GS (stage 1).
//
// Included at the end of gs_cpu_backend.cpp. With PS2X_GS_GPU=1 the GS thread draws with OpenGL 4.3 compute
// shaders into a copy of GS local memory kept on the GPU (same 4 MB layout, same swizzling), following the
// CPU backend's pixel pipeline step by step. The CPU copy (m_vram) is only brought up to date when something
// reads local memory: a vblank capture, a local->host transfer, ReadVram or SnapshotVram.
//
// Ordering: queued primitives are drawn by one dispatch per batch, one invocation per pixel walking the
// primitives of its 16x16 tile in submission order, so overlapping primitives keep their order per pixel.
// A batch only holds primitives with the same frame/depth target that never read memory another queued
// primitive writes; anything else (CLUT loads, transfers, clears) runs as its own small dispatch, after
// the batch when it touches the batch's pages. Host->local image data is queued as packed pixels and drawn
// into the GPU copy by one dispatch just before the next GPU operation (PS2X_GS_GPU_UPLOAD=0: the old way,
// through m_vram); WriteVram lands in m_vram and is sent as (word, value, mask) triples the same way.

#include <condition_variable>
#include "haven_gl.h"
#include "haven_gs_addr.h"
#include "haven_gs_gpu_shaders.h"
#include "haven_native_gl.inl"
#include "haven_ssrt.inl"

#include <deque>
#include <unordered_map>
#include <string>
#include <time.h>
#if defined(_WIN32) && __has_include(<pthread_time.h>)
#include <pthread_time.h> // clock_gettime(CLOCK_THREAD_CPUTIME_ID) on MinGW (winpthreads)
#endif
#include <chrono>
#include <algorithm>

namespace HavenGpuTypes
{
    static const char kHavenPresentCsBody[] = R"GLSL(
layout(local_size_x = 16, local_size_y = 16) in;
layout(rgba8, binding = 0) writeonly uniform image2D uOutTex;
uniform uvec4 uDisp1; // fbp1(block), fbw1, psm1, origX1 | (origY1 << 16)
uniform uvec4 uDisp2; // fbp2(block), fbw2, psm2, origX2 | (origY2 << 16)
uniform uvec4 uDim;   // outW, outH, w1 | (h1 << 16), w2 | (h2 << 16)
uniform uvec4 uMode;  // flags (0:v1,1:v2,2:lineDbl,3:mmod,4:slbg), bgcolor, pmodeAlp, 0

uvec4 readDispPx(uvec4 d, uint x, uint y)
{
    uint raw = readPx(d.z, d.x, d.y, x + (d.w & 0xFFFFu), y + (d.w >> 16));
    if (d.z == 0x00u)
        return uvec4(raw & 0xFFu, (raw >> 8) & 0xFFu, (raw >> 16) & 0xFFu, raw >> 24);
    if (d.z == 0x01u)
        return uvec4(raw & 0xFFu, (raw >> 8) & 0xFFu, (raw >> 16) & 0xFFu, 0x80u);
    if (d.z == 0x02u || d.z == 0x0Au)
    {
        uint c = rgba5551to8888(raw);
        return uvec4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24);
    }
    return uvec4(0u, 0u, 0u, 0x80u);
}

uint blendDispCh(uint src, uint dst, uint factor)
{
    int delta = int(src) - int(dst);
    int v = int(dst) + (delta * int(factor)) / 255;
    return uint(clamp(v, 0, 255));
}

void main()
{
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uDim.x || p.y >= uDim.y)
        return;
    uint flags = uMode.x;
    bool v1 = (flags & 1u) != 0u;
    bool v2 = (flags & 2u) != 0u;
    bool lineDbl = (flags & 4u) != 0u;
    bool mmod = (flags & 8u) != 0u;
    bool slbg = (flags & 16u) != 0u;
    uint sy = lineDbl ? (p.y >> 1) : p.y;
    uint w1 = uDim.z & 0xFFFFu, h1 = uDim.z >> 16;
    uint w2 = uDim.w & 0xFFFFu, h2 = uDim.w >> 16;

    uvec4 outC = uvec4(0u, 0u, 0u, 255u);
    if (v1 && v2)
    {
        outC = uvec4(uMode.y & 0xFFu, (uMode.y >> 8) & 0xFFu, (uMode.y >> 16) & 0xFFu, uMode.z & 0xFFu);
        if (!slbg && p.x < w2 && sy < h2)
            outC = readDispPx(uDisp2, p.x, sy);
        if (p.x < w1 && sy < h1)
        {
            uvec4 src = readDispPx(uDisp1, p.x, sy);
            uint factor = mmod ? (uMode.z & 0xFFu) : min(255u, src.a * 2u);
            outC.r = blendDispCh(src.r, outC.r, factor);
            outC.g = blendDispCh(src.g, outC.g, factor);
            outC.b = blendDispCh(src.b, outC.b, factor);
        }
    }
    else if (v1)
    {
        if (p.x < w1 && sy < h1)
            outC = readDispPx(uDisp1, p.x, sy);
    }
    else if (v2)
    {
        if (p.x < w2 && sy < h2)
            outC = readDispPx(uDisp2, p.x, sy);
    }
    imageStore(uOutTex, ivec2(p), vec4(float(outC.r), float(outC.g), float(outC.b), 255.0) / 255.0);
}
)GLSL";

    // haven-local (#6): Direct GPU-resident presentation straight from ColorSurface GL textures (zero bufVram!)
    static const char kHavenPresentDirectCsBody[] = R"GLSL(
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uTexDisp1;
layout(binding = 1) uniform sampler2D uTexDisp2;
layout(rgba8, binding = 0) writeonly uniform image2D uOutTex;
uniform uvec4 uDisp1; // psm1, origX1 | (origY1 << 16), 0, 0
uniform uvec4 uDisp2; // psm2, origX2 | (origY2 << 16), 0, 0
uniform uvec4 uDim;   // outW, outH, w1 | (h1 << 16), w2 | (h2 << 16)
uniform uvec4 uMode;  // flags (0:v1,1:v2,2:lineDbl,3:mmod,4:slbg), bgcolor, pmodeAlp, 0

uvec4 readTexPx(sampler2D s, uvec4 d, uint x, uint y)
{
    ivec2 coord = ivec2(int(x + (d.y & 0xFFFFu)), int(y + (d.y >> 16)));
    vec4 cf = texelFetch(s, coord, 0);
    uvec4 c = uvec4(clamp(floor(cf * 255.0 + 0.5), 0.0, 255.0));
    if (d.x == 0x01u)
        c.a = 0x80u;
    return c;
}

uint blendDispCh(uint src, uint dst, uint factor)
{
    int delta = int(src) - int(dst);
    int v = int(dst) + (delta * int(factor)) / 255;
    return uint(clamp(v, 0, 255));
}

void main()
{
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uDim.x || p.y >= uDim.y)
        return;
    uint flags = uMode.x;
    bool v1 = (flags & 1u) != 0u;
    bool v2 = (flags & 2u) != 0u;
    bool lineDbl = (flags & 4u) != 0u;
    bool mmod = (flags & 8u) != 0u;
    bool slbg = (flags & 16u) != 0u;
    uint sy = lineDbl ? (p.y >> 1) : p.y;
    uint w1 = uDim.z & 0xFFFFu, h1 = uDim.z >> 16;
    uint w2 = uDim.w & 0xFFFFu, h2 = uDim.w >> 16;

    uvec4 outC = uvec4(0u, 0u, 0u, 255u);
    if (v1 && v2)
    {
        outC = uvec4(uMode.y & 0xFFu, (uMode.y >> 8) & 0xFFu, (uMode.y >> 16) & 0xFFu, uMode.z & 0xFFu);
        if (!slbg && p.x < w2 && sy < h2)
            outC = readTexPx(uTexDisp2, uDisp2, p.x, sy);
        if (p.x < w1 && sy < h1)
        {
            uvec4 src = readTexPx(uTexDisp1, uDisp1, p.x, sy);
            uint factor = mmod ? (uMode.z & 0xFFu) : min(255u, src.a * 2u);
            outC.r = blendDispCh(src.r, outC.r, factor);
            outC.g = blendDispCh(src.g, outC.g, factor);
            outC.b = blendDispCh(src.b, outC.b, factor);
        }
    }
    else if (v1)
    {
        if (p.x < w1 && sy < h1)
            outC = readTexPx(uTexDisp1, uDisp1, p.x, sy);
    }
    else if (v2)
    {
        if (p.x < w2 && sy < h2)
            outC = readTexPx(uTexDisp2, uDisp2, p.x, sy);
    }
    imageStore(uOutTex, ivec2(p), vec4(float(outC.r), float(outC.g), float(outC.b), 255.0) / 255.0);
}
)GLSL";

    struct HavenDirectPresentShared
    {
        std::condition_variable ready;
        std::mutex mtx;
        bool enabled = false;
        GLuint texId = 0;
        GLuint prevTexId = 0;
        GLsync fence = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t prevWidth = 0;
        uint32_t prevHeight = 0;
        uint64_t seq = 0;
        uint64_t lastWaitedSeq = 0;
        std::chrono::steady_clock::time_point pubTime{}; // when the newest picture was handed over (frame lock)
        GLuint hudTex = 0;                    // HDR (patch 52): 2D mask of the newest picture
        float hudRect[4] = {0.f, 0.f, 1.f, 1.f};
        bool hudWorld = false;
    };
    static HavenDirectPresentShared g_havenDirectPresent;

    // haven-local (patch 52): per frame buffer, which PS2 pixels were drawn by 2D text / dials / menus, and whether the
    // picture holds 3D scenery at all (movies and logos do not). Only kept up while the window shows HDR.
    struct HavenHudMasks
    {
        static constexpr int kW = 640, kH = 512;
        struct Mask
        {
            uint32_t fbp = ~0u;
            bool shown = false;
            int world = 0, age = 0;
            uint64_t used = 0;
            std::vector<uint8_t> px;
        };
        std::array<Mask, 4> masks;
        Mask *last = nullptr;
        uint64_t clock = 0;

        Mask *find(uint32_t fbp)
        {
            if (last && last->fbp == fbp)
                return last;
            for (Mask &m : masks)
                if (m.fbp == fbp)
                    return last = &m;
            return nullptr;
        }
        Mask &open(uint32_t fbp) // the first draw after the buffer was shown starts a new picture
        {
            Mask *m = find(fbp);
            if (!m)
            {
                m = &*std::min_element(masks.begin(), masks.end(), [](const Mask &a, const Mask &b) { return a.used < b.used; });
                m->fbp = fbp;
                m->shown = true;
                last = m;
            }
            if (m->shown)
            {
                m->px.assign(static_cast<size_t>(kW) * kH, 0u);
                m->world = 0;
                m->shown = false;
            }
            m->age = 0;
            m->used = ++clock;
            return *m;
        }
        void note(const GSDrawState &state) // every draw
        {
            const auto &ctx = state.context;
            if (ctx.frame.fbw != 10u)
                return;
            Mask &m = open(ctx.frame.fbp);
            if (!ctx.zbuf.zmask && ((ctx.test >> 16u) & 1u) && ((ctx.test >> 17u) & 3u) >= 2u)
                ++m.world;
        }
        void mark(const GSPrimitiveBatch &batch)
        {
            const auto &ctx = batch.state.context;
            if (ctx.frame.fbw != 10u || batch.vertexCount == 0u)
                return;
            const float ox = static_cast<float>(ctx.xyoffset.ofx) / 16.0f, oy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
            float x[3], y[3];
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (int i = 0; i < batch.vertexCount; ++i)
            {
                x[i] = batch.vertices[static_cast<size_t>(i)].x - ox;
                y[i] = batch.vertices[static_cast<size_t>(i)].y - oy;
                x0 = std::min(x0, x[i]); x1 = std::max(x1, x[i]);
                y0 = std::min(y0, y[i]); y1 = std::max(y1, y[i]);
            }
            // Fades, menu dimming and other plain sheets over the whole picture are not text.
            if (!batch.state.prim.tme && x1 - x0 >= 600.0f && y1 - y0 >= 300.0f)
                return;
            Mask &m = open(ctx.frame.fbp);
            const int ix0 = std::max({static_cast<int>(std::floor(x0)), static_cast<int>(ctx.scissor.x0), 0});
            const int iy0 = std::max({static_cast<int>(std::floor(y0)), static_cast<int>(ctx.scissor.y0), 0});
            const int ix1 = std::min({static_cast<int>(std::ceil(x1)), static_cast<int>(ctx.scissor.x1) + 1, kW});
            const int iy1 = std::min({static_cast<int>(std::ceil(y1)), static_cast<int>(ctx.scissor.y1) + 1, kH});
            if (ix0 >= ix1 || iy0 >= iy1)
                return;
            const float area = batch.vertexCount == 3u ? (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]) : 0.0f;
            for (int py = iy0; py < iy1; ++py)
            {
                uint8_t *row = &m.px[static_cast<size_t>(py) * kW];
                if (batch.vertexCount != 3u)
                {
                    std::fill(row + ix0, row + ix1, uint8_t(255));
                    continue;
                }
                for (int px = ix0; px < ix1; ++px)
                {
                    bool in = true;
                    for (int e = 0; e < 3 && in; ++e) // inside, or within about a pixel of the edge
                    {
                        const int n = (e + 1) % 3;
                        const float dx = x[n] - x[e], dy = y[n] - y[e];
                        const float side = dx * (static_cast<float>(py) + 0.5f - y[e]) - dy * (static_cast<float>(px) + 0.5f - x[e]);
                        in = (area >= 0.0f ? side : -side) >= -(std::fabs(dx) + std::fabs(dy));
                    }
                    if (in)
                        row[px] = 255u;
                }
            }
        }
    };

    struct HavenGpuPrim
    {
        uint32_t type, state;
        int32_t bx0, by0, bx1, by1;
        float fx0, fy0, fx1, fy1, fx2, fy2;
        float winding, invAbsDenom;
        uint32_t rgba0, rgba1, rgba2;
        float s0, s1, s2, t0, t1, t2, q0, q1, q2;
        uint32_t uv0, uv1, uv2;
        uint32_t fog0, fog1, fog2;
        uint32_t z0lo, z0hi, z1lo, z1hi, z2lo, z2hi;
    };
    static_assert(sizeof(HavenGpuPrim) == 38u * 4u, "HPrim layout");

    struct HavenGpuState
    {
        uint32_t fbp, fbw, fpsm, fbmsk;
        uint32_t zbp, zpsm, zmask, ztest;
        uint32_t scx0, scx1, scy0, scy1;
        uint32_t tbp0, tbw, tpsm, tcctfx;
        uint32_t cpsm, csm, csa, wrapUV;
        uint32_t minU, maxU, minV, maxV;
        uint32_t texW, texH, flags, alphaReg;
        uint32_t testReg, texa, fogcol, clutSlot;
        bool operator==(const HavenGpuState &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
    };
    static_assert(sizeof(HavenGpuState) == 32u * 4u, "HState layout");

    struct HavenGpuStateHash
    {
        size_t operator()(const HavenGpuState &s) const
        {
            const uint32_t *w = reinterpret_cast<const uint32_t *>(&s);
            uint64_t h = 1469598103934665603ull;
            for (size_t i = 0; i < sizeof(s) / 4u; ++i)
                h = (h ^ w[i]) * 1099511628211ull;
            return static_cast<size_t>(h);
        }
    };

    constexpr uint32_t kHavenF_IIP = 1u, kHavenF_TME = 2u, kHavenF_FGE = 4u, kHavenF_ABE = 8u, kHavenF_FST = 16u,
                       kHavenF_LINEAR = 32u, kHavenF_PABE = 64u, kHavenF_FBA = 128u, kHavenF_SNAP = 256u;

    constexpr uint32_t kHavenTileGrid = 128u;    // 16x16 tiles over the 2048x2048 coordinate space
    constexpr uint32_t kHavenClutSlots = 1024u;  // palette versions queued primitives can refer to
    constexpr size_t kHavenMaxBatch = 8192u;

    inline uint32_t havenPack(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint32_t>(r) | (static_cast<uint32_t>(g) << 8) | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(a) << 24);
    }

    inline bool havenGpuDebug()
    {
        static const bool on = []()
        {
            const char *v = std::getenv("PS2X_GS_GPU_DEBUG");
            return v && (v[0] == '1' || v[0] == '2');
        }();
        return on;
    }
}

using namespace HavenGpuTypes;

struct HavenGsGpu
{
    HavenGL gl{};
    HavenNativeGl nativeGl{}; // haven-local: native OpenGL 4.3 hardware rasterizer + texture cache
    HavenSsrtNS::SsrtState ssrt{}; // haven-local: Screen-Space Ray Tracing (SSGI + RTAO + SSR)
    GLuint progDraw = 0, progWrite = 0, progClut = 0, progL2L = 0, progClear = 0, progCopy = 0, progUpload = 0, progPresent = 0, progPresentDirect = 0;
    GLint uCopyFirst = -1, uCopyCount = -1;
    GLint uPresDisp1 = -1, uPresDisp2 = -1, uPresDim = -1, uPresMode = -1;
    GLint uPresDirDisp1 = -1, uPresDirDisp2 = -1, uPresDirDim = -1, uPresDirMode = -1;
    static constexpr int kPresentSlots = 4;
    GLuint texPresent[kPresentSlots] = {0, 0, 0, 0};
    // haven-local (#20 stage 2): Haven's shadow buffer state (fbp in blocks). Phase 1 = cleared with alpha 0 this
    // cycle (alpha holds no bits outside the volume masks yet), 2 = alpha bit 7 copied from green (pass 4 done).
    uint32_t shadowFbp = 0xFFFFFFFFu, shadowFbw = 0u;
    int shadowPhase = 0;
    bool inShadowXform = false;
    uint64_t statShadowVol = 0, statShadowSkip = 0;
    uint32_t texPresentW[kPresentSlots] = {0, 0, 0, 0};
    uint32_t texPresentH[kPresentSlots] = {0, 0, 0, 0};
    GLsync presentFence[kPresentSlots] = {nullptr, nullptr, nullptr, nullptr};
    int presentNext = 0;

    HavenHudMasks hud; // HDR (patch 52)
    GLuint texHud[kPresentSlots] = {0, 0, 0, 0};
    bool uploadHudMask(int slot, uint32_t fbp, bool &world)
    {
        HavenHudMasks::Mask *m = hud.find(fbp);
        if (!m || m->px.empty() || ++m->age > 30) // nothing drawn into this buffer for half a second: a movie or a still
            return false;
        m->shown = true;
        world = m->world >= 8;
        constexpr GLenum kR8 = 0x8229u, kRed = 0x1903u;
        if (texHud[slot] == 0u)
        {
            gl.GenTextures(1, &texHud[slot]);
            gl.BindTexture(HGL_TEXTURE_2D, texHud[slot]);
            gl.TexStorage2D(HGL_TEXTURE_2D, 1, kR8, HavenHudMasks::kW, HavenHudMasks::kH);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_LINEAR);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_LINEAR);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
        }
        gl.BindTexture(HGL_TEXTURE_2D, texHud[slot]);
        gl.TexSubImage2D(HGL_TEXTURE_2D, 0, 0, 0, HavenHudMasks::kW, HavenHudMasks::kH, kRed, HGL_UNSIGNED_BYTE, m->px.data());
        gl.BindTexture(HGL_TEXTURE_2D, 0);
        return true;
    }

    void ensurePresentTex(int slot, uint32_t w, uint32_t h)
    {
        if (texPresent[slot] != 0u && texPresentW[slot] == w && texPresentH[slot] == h)
            return;
        if (texPresent[slot] != 0u)
        {
            {
                std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
                if (g_havenDirectPresent.texId == texPresent[slot])
                {
                    g_havenDirectPresent.texId = 0;
                    g_havenDirectPresent.fence = nullptr;
                }
                if (g_havenDirectPresent.prevTexId == texPresent[slot])
                {
                    g_havenDirectPresent.prevTexId = 0;
                    g_havenDirectPresent.prevWidth = 0;
                    g_havenDirectPresent.prevHeight = 0;
                }
            }
            gl.DeleteTextures(1, &texPresent[slot]);
            texPresent[slot] = 0;
        }
        gl.GenTextures(1, &texPresent[slot]);
        gl.BindTexture(HGL_TEXTURE_2D, texPresent[slot]);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_LINEAR);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_LINEAR);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
        gl.BindTexture(HGL_TEXTURE_2D, 0);
        texPresentW[slot] = w;
        texPresentH[slot] = h;
    }
    GLuint bufCapture[2] = {0, 0};
    GLsync captureFence[2] = {nullptr, nullptr};
    GSPresentationRequest captureDisplay[2]{};
    int captureNext = 0;
    GLuint bufTables = 0, bufVram = 0, bufSnap = 0, bufPrims = 0, bufStates = 0, bufTiles = 0, bufList = 0, bufClut = 0, bufWrites = 0, bufUpData = 0, bufUpSegs = 0;
    size_t capPrims = 0, capStates = 0, capTiles = 0, capList = 0, capWrites = 0, capUpData = 0, capUpSegs = 0;
    GLint uWriteCount = -1, uClutA = -1, uClutB = -1, uClutSlot = -1, uL2LS = -1, uL2LD = -1, uL2LR = -1;
    GLint uUpSegCount = -1, uUpTotal = -1;
    GLint uClearF = -1, uClearRect = -1, uClearMask = -1;

    // queued primitives
    std::vector<HavenGpuPrim> prims;
    std::vector<HavenGpuState> states;
    std::unordered_map<HavenGpuState, uint32_t, HavenGpuStateHash> stateIndex;
    std::bitset<512> drawWritePages, drawReadPages; // frame|depth pages written; every page sampled
    // Every 256-byte block sampled (finer than drawReadPages: games keep several small textures in one page and
    // upload the next one while primitives that sample its neighbours are still queued).
    std::bitset<16384> drawReadBlocks;
    uint64_t lastReadKey = ~0ull;
    std::bitset<512> drawFramePages, drawDepthPages, pageReadPages;
    // Rectangles in frame coordinates: written by queued primitives, and sampled by queued primitives whose
    // texture has the frame's addressing (offscreen parts of the frame buffer used as textures).
    std::vector<std::array<int, 4>> drawRects, readRects;
    // The snapshot buffer holds these pages as they were before the queued primitives drew (valid until
    // anything writes local memory).
    bool snapValid = false;
    bool batchUsesSnap = false;
    PageSpan snapSpan{};
    uint64_t targetKey = 0;
    bool haveTarget = false;

    // binning scratch
    std::vector<uint32_t> tileCount = std::vector<uint32_t>(kHavenTileGrid * kHavenTileGrid, 0u);
    std::vector<uint32_t> tileFirst = std::vector<uint32_t>(kHavenTileGrid * kHavenTileGrid, 0u);
    std::vector<uint32_t> touched;
    std::vector<uint32_t> tileRecords;
    std::vector<uint32_t> tileList;

    // CPU writes waiting to be sent
    std::vector<uint32_t> mask = std::vector<uint32_t>(GSMem::MEMORY_SIZE / 4u, 0u);
    std::vector<uint32_t> dirty;
    std::vector<uint32_t> writeRecords;
    // host->local image data waiting to be sent (drawn by progUpload; see addUpload)
    std::vector<uint32_t> upData, upSegs;
    std::bitset<512> upPages;
    uint32_t upPixels = 0;
    // haven-local (#6): Deferred bufVram upload queue & PC-side contiguous transfer assembler.
    // In VRAM-free mode, host->local uploads are recorded in nativeGl.pcUploads and queued here
    // instead of immediately dispatching progUpload; superseded full uploads to the exact same
    // (dbp, dbw, psm, w, h) are dropped, and progUpload only runs if a fallback/readback reads bufVram!
    struct DeferredUploadRec
    {
        uint32_t psm = 0, dbp = 0, dbw = 0, dsax = 0, dsay = 0, rrw = 0, rrh = 0;
        uint32_t firstPixel = 0, pixels = 0, inBits = 0;
        uint32_t spanFirst = 0, spanCount = 0;
        bool fullCover = false;
        std::vector<uint8_t> data;
    };
    std::vector<DeferredUploadRec> deferredUploads;
    uint64_t deferredUploadBytes = 0ull;
    static constexpr uint64_t kMaxDeferredUploadBytes = 24ull * 1024ull * 1024ull;
    // Current clean host->local transfer being assembled for nativeGl.recordPcUpload
    bool pcXferActive = false;
    uint32_t pcXferDbp = 0, pcXferDbw = 0, pcXferPsm = 0, pcXferW = 0, pcXferH = 0;
    uint32_t pcXferFirst = 0, pcXferCount = 0;
    std::vector<uint8_t> pcXferBuf;
    // haven-local: identical re-uploads. sigGen[signature] = page generation its pages got from that upload; an
    // upload with the same signature whose pages all still have that generation (nothing wrote them since) is
    // skipped: VRAM already holds exactly that data, and the GL texture cache keeps its decoded textures.
    std::unordered_map<uint64_t, uint64_t> upSigGen;
    std::vector<uint64_t> upPendingSigs;
    uint64_t statUpSkipPx = 0, statUpNoSig = 0, statUpGenMiss = 0, statUpBlocked = 0;

    uint32_t clutSlot = 0;

    // haven-local: fast-path cache for consecutive Submit(1) 3-vertex GL triangles with identical GSDrawState
    bool lastTriFastValid = false;
    bool lastTriFastCanCache = false;
    GSDrawState lastTriState{};
    float lastTriFastOfx = 0.0f, lastTriFastOfy = 0.0f;
    double lastTriFastZInv = 1.0 / 16777216.0;
    float lastTriFastUvScaleX = 1.0f, lastTriFastUvScaleY = 1.0f;
    bool lastTriFastIip = false;

    // stats
    uint64_t statBatches = 0, statPrims = 0, statWrites = 0, statReadbacks = 0, statClut = 0, statTiles = 0, statSnapshots = 0, statSnapshotPrims = 0, statUploadPx = 0;
    // milliseconds spent on the GS thread: per command kind, then pieces
    enum { kTSubmit, kTClut, kTTransfer, kTUpload, kTClear, kTWrite, kTCapture, kTReadback, kTIdle, kTBin, kTGpuDraw, kTGpuOther, kTCount };
    double tms[kTCount] = {};
    struct Timer
    {
        double &slot;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit Timer(double &s) : slot(s) {}
        ~Timer() { slot += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
    };
    // GPU time per kind of work, from timer queries (with PS2X_GS_GPU_DEBUG)
    enum { kGDraw, kGWrite, kGSnap, kGClut, kGL2L, kGClear, kGRead, kGCount };
    double gms[kGCount] = {};
    uint64_t gcount[kGCount] = {};
    std::vector<GLuint> freeQueries;
    std::deque<std::pair<GLuint, int>> pendingQueries;
    void qBegin(int slot)
    {
        if (!havenGpuDebug())
            return;
        GLuint q = 0;
        if (freeQueries.empty())
            gl.GenQueries(1, &q);
        else
        {
            q = freeQueries.back();
            freeQueries.pop_back();
        }
        gl.BeginQuery(HGL_TIME_ELAPSED, q);
        pendingQueries.emplace_back(q, slot);
    }
    void qEnd()
    {
        if (havenGpuDebug())
            gl.EndQuery(HGL_TIME_ELAPSED);
    }
    void qPoll()
    {
        while (!pendingQueries.empty())
        {
            const auto [q, slot] = pendingQueries.front();
            GLint available = 0;
            gl.GetQueryObjectiv(q, HGL_QUERY_RESULT_AVAILABLE, &available);
            if (!available)
                break;
            GLuint64 ns = 0;
            gl.GetQueryObjectui64v(q, HGL_QUERY_RESULT, &ns);
            gms[slot] += ns / 1.0e6;
            ++gcount[slot];
            freeQueries.push_back(q);
            pendingQueries.pop_front();
        }
    }
    // PS2X_GS_GPU_DEBUG=2: wait for each dispatch so its GPU time can be measured (slow)
    void gpuWait(int slot)
    {
        static const bool on = []() { const char *v = std::getenv("PS2X_GS_GPU_DEBUG"); return v && v[0] == '2'; }();
        if (!on)
            return;
        Timer t(tms[slot]);
        gl.Finish();
    }
    std::chrono::steady_clock::time_point statSince = std::chrono::steady_clock::now();

    void markBits(uint32_t bit, uint32_t bits)
    {
        const uint32_t w = (bit >> 5) & (GSMem::MEMORY_SIZE / 4u - 1u);
        const uint32_t m = (bits >= 32u ? 0xFFFFFFFFu : ((1u << bits) - 1u)) << (bit & 31u);
        if (mask[w] == 0u)
            dirty.push_back(w);
        mask[w] |= m;
    }

    GLuint compile(const char *defines, const char *body, const char *name)
    {
        std::string src = "#version 430\n";
        src += defines;
        src += kHavenGsTablesGlsl;
        src += kHavenGsCommonGlsl;
        src += body;
        const char *p = src.c_str();
        GLuint sh = gl.CreateShader(HGL_COMPUTE_SHADER);
        gl.ShaderSource(sh, 1, &p, nullptr);
        gl.CompileShader(sh);
        GLint ok = 0;
        gl.GetShaderiv(sh, HGL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[4096] = {};
            gl.GetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
            std::cerr << "[haven-gpu] " << name << " shader failed to compile:\n" << log << std::endl;
            return 0;
        }
        GLuint prog = gl.CreateProgram();
        gl.AttachShader(prog, sh);
        gl.LinkProgram(prog);
        gl.GetProgramiv(prog, HGL_LINK_STATUS, &ok);
        gl.DeleteShader(sh);
        if (!ok)
        {
            char log[4096] = {};
            gl.GetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
            std::cerr << "[haven-gpu] " << name << " shader failed to link:\n" << log << std::endl;
            return 0;
        }
        return prog;
    }

    // GPU-only memory (local memory, snapshot, palettes) is created as written and read by the GPU, so the
    // driver keeps it in video memory; with a "draw" hint NVIDIA kept it in system RAM and every copy and
    // shader access crossed PCIe.
    GLuint makeBuffer(size_t bytes, GLenum usage = HGL_DYNAMIC_COPY)
    {
        GLuint b = 0;
        gl.GenBuffers(1, &b);
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, b);
        gl.BufferData(HGL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, usage);
        return b;
    }

    // Uploads data into a stream buffer, growing it as needed.
    void stream(GLuint buffer, size_t &capacity, const void *data, size_t bytes)
    {
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, buffer);
        if (bytes > capacity)
        {
            capacity = std::max(bytes, capacity * 2u);
            gl.BufferData(HGL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(capacity), nullptr, HGL_STREAM_DRAW);
        }
        else
        {
            // orphan so the driver need not wait for the previous dispatch
            gl.BufferData(HGL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(capacity), nullptr, HGL_STREAM_DRAW);
        }
        if (bytes)
            gl.BufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(bytes), data);
    }

    bool init(void *(*getProc)(const char *), const uint8_t *vram, const uint16_t *clut)
    {
        const char *missing = nullptr;
        if (!gl.load(getProc, &missing))
        {
            std::cerr << "[haven-gpu] OpenGL function missing: " << (missing ? missing : "?") << std::endl;
            return false;
        }
        std::cerr << "[haven-gpu] OpenGL " << gl.GetString(HGL_VERSION) << " on " << gl.GetString(HGL_RENDERER) << std::endl;
        progDraw = compile("", kHavenGsDrawGlsl, "draw");
        progWrite = compile("#define HAVEN_MASKWRITE\n", kHavenGsMiscGlsl, "write");
        progClut = compile("#define HAVEN_CLUT\n", kHavenGsMiscGlsl, "clut");
        progL2L = compile("#define HAVEN_L2L\n", kHavenGsMiscGlsl, "transfer");
        progClear = compile("#define HAVEN_CLEAR\n", kHavenGsMiscGlsl, "clear");
        progCopy = compile("#define HAVEN_COPY\n#define HAVEN_SNAP_WRITABLE\n", kHavenGsMiscGlsl, "copy");
        progUpload = compile("#define HAVEN_UPLOAD\n", kHavenGsMiscGlsl, "upload");
        progPresent = compile("", kHavenPresentCsBody, "present");
        progPresentDirect = compile("", kHavenPresentDirectCsBody, "presentDirect");
        if (!progDraw || !progWrite || !progClut || !progL2L || !progClear || !progCopy || !progUpload || !progPresent || !progPresentDirect)
            return false;
        uCopyFirst = gl.GetUniformLocation(progCopy, "uFirst");
        uCopyCount = gl.GetUniformLocation(progCopy, "uCount");
        uPresDisp1 = gl.GetUniformLocation(progPresent, "uDisp1");
        uPresDisp2 = gl.GetUniformLocation(progPresent, "uDisp2");
        uPresDim = gl.GetUniformLocation(progPresent, "uDim");
        uPresMode = gl.GetUniformLocation(progPresent, "uMode");
        uPresDirDisp1 = gl.GetUniformLocation(progPresentDirect, "uDisp1");
        uPresDirDisp2 = gl.GetUniformLocation(progPresentDirect, "uDisp2");
        uPresDirDim = gl.GetUniformLocation(progPresentDirect, "uDim");
        uPresDirMode = gl.GetUniformLocation(progPresentDirect, "uMode");
        uWriteCount = gl.GetUniformLocation(progWrite, "uCount");
        uUpSegCount = gl.GetUniformLocation(progUpload, "uSegCount");
        uUpTotal = gl.GetUniformLocation(progUpload, "uTotal");
        uClutA = gl.GetUniformLocation(progClut, "uA");
        uClutB = gl.GetUniformLocation(progClut, "uB");
        uClutSlot = gl.GetUniformLocation(progClut, "uSlot");
        uL2LS = gl.GetUniformLocation(progL2L, "uS");
        uL2LD = gl.GetUniformLocation(progL2L, "uD");
        uL2LR = gl.GetUniformLocation(progL2L, "uR");
        uClearF = gl.GetUniformLocation(progClear, "uF");
        uClearRect = gl.GetUniformLocation(progClear, "uRect");
        uClearMask = gl.GetUniformLocation(progClear, "uMask");

        {
            std::vector<uint32_t> tab;
            const uint16_t *blk[8] = {kBlkCT32, kBlkZ32, kBlkCT16, kBlkCT16S, kBlkZ16, kBlkZ16S, kBlkT8, kBlkT4};
            const uint16_t *pix[8] = {kPixCT32, kPixZ32, kPixCT16, kPixCT16S, kPixZ16, kPixZ16S, kPixT8, kPixT4};
            const uint32_t pixCount[8] = {64, 64, 128, 128, 128, 128, 256, 512};
            for (int l = 0; l < 8; ++l)
                tab.insert(tab.end(), blk[l], blk[l] + 32);
            for (int l = 0; l < 8; ++l)
                tab.insert(tab.end(), pix[l], pix[l] + pixCount[l]);
            bufTables = makeBuffer(tab.size() * 4u, HGL_STATIC_DRAW);
            gl.BufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(tab.size() * 4u), tab.data());
        }
        bufVram = makeBuffer(GSMem::MEMORY_SIZE);
        bufCapture[0] = makeBuffer(GSMem::MEMORY_SIZE, HGL_STREAM_READ);
        bufCapture[1] = makeBuffer(GSMem::MEMORY_SIZE, HGL_STREAM_READ);
        for (int i = 0; i < 3; ++i)
            ensurePresentTex(i, kHostFrameWidth, kHostFrameHeight);
        bufSnap = makeBuffer(GSMem::MEMORY_SIZE);
        bufClut = makeBuffer(kHavenClutSlots * 512u * 4u);
        bufPrims = makeBuffer(4096, HGL_STREAM_DRAW);
        bufStates = makeBuffer(4096, HGL_STREAM_DRAW);
        bufTiles = makeBuffer(4096, HGL_STREAM_DRAW);
        bufList = makeBuffer(4096, HGL_STREAM_DRAW);
        bufWrites = makeBuffer(4096, HGL_STREAM_DRAW);
        bufUpData = makeBuffer(4096, HGL_STREAM_DRAW);
        bufUpSegs = makeBuffer(4096, HGL_STREAM_DRAW);
        capPrims = capStates = capTiles = capList = capWrites = capUpData = capUpSegs = 4096;
        upload(vram);
        resetClut(clut);
        nativeGl.init(gl);
        return gl.GetError() == HGL_NO_ERROR;
    }

    void barrier() { gl.MemoryBarrier(HGL_ALL_BARRIER_BITS); }

    const uint8_t *uploadedFrom = nullptr; // the CPU memory the GPU copy was made from

    void upload(const uint8_t *vram)
    {
        nativeGl.materializeAll(gl, bufVram, bufSnap, bufTables);
        nativeGl.invalidateAllSurfaces();
        nativeGl.bumpAllPages();
        uploadedFrom = vram;
        deferredUploads.clear();
        deferredUploadBytes = 0ull;
        pcXferActive = false;
        pcXferBuf.clear();
        upData.clear();
        upSegs.clear();
        upPages.reset();
        upPixels = 0;
        for (uint32_t w : dirty)
            mask[w] = 0u;
        dirty.clear();
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufVram);
        gl.BufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, GSMem::MEMORY_SIZE, vram);
        barrier();
    }

    void resetClut(const uint16_t *clut)
    {
        uint32_t words[512];
        for (int i = 0; i < 512; ++i)
        {
            words[i] = clut ? clut[i] : 0u;
            nativeGl.pcClut[i] = words[i];
        }
        nativeGl.pcClutValid = true;
        nativeGl.gpuClutDirty = false;
        clutSlot = 0;
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufClut);
        gl.BufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, sizeof(words), words);
        barrier();
    }

    // Lazily upload PC-side CLUT to bufClut only when compute-GS or progDecodeTex fallback actually needs it.
    void syncClutToGpu(const uint8_t *vram)
    {
        if (!nativeGl.gpuClutDirty)
            return;
        uint32_t next = clutSlot + 1u;
        if (next >= kHavenClutSlots)
        {
            flushDraws(vram, 26);
            clutSlot = 0u;
            next = 1u;
        }
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufClut);
        gl.BufferSubData(HGL_SHADER_STORAGE_BUFFER, static_cast<GLintptr>(next * 2048u), 2048, nativeGl.pcClut.data());
        barrier();
        clutSlot = next;
        nativeGl.gpuClutDirty = false;
    }

    void bindCommon()
    {
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
    }

    // Dispatch the currently packed upData/upSegs batch into bufVram (low-level helper).
    void dispatchUploadBatch(bool updatePageGen)
    {
        if (upSegs.empty())
            return;
        const uint32_t segCount = static_cast<uint32_t>(upSegs.size() / 8u);
        const uint32_t total = upPixels;
        const std::bitset<512> touchedUpPages = upPages;
        upData.push_back(0u); // a pixel ending exactly on the last word may still read the next one
        stream(bufUpData, capUpData, upData.data(), upData.size() * 4u);
        stream(bufUpSegs, capUpSegs, upSegs.data(), upSegs.size() * 4u);
        upData.clear();
        upSegs.clear();
        upPages.reset();
        upPixels = 0;
        snapValid = false;
        gl.UseProgram(progUpload);
        bindCommon();
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 1, bufUpData);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 2, bufUpSegs);
        gl.Uniform1ui(uUpSegCount, segCount);
        gl.Uniform1ui(uUpTotal, total);
        qBegin(kGWrite);
        gl.DispatchCompute((total + 63u) / 64u, 1, 1);
        barrier();
        qEnd();
        gpuWait(kTGpuOther);
        if (updatePageGen && nativeGl.ready)
        {
            const uint64_t gen = nativeGl.nextGen++;
            for (uint32_t p = 0; p < 512u; ++p)
                if (touchedUpPages.test(p))
                    nativeGl.pageGen[p] = gen;
            if (upSigGen.size() > 65536u)
                upSigGen.clear();
            for (uint64_t sig : upPendingSigs)
                upSigGen[sig] = gen;
        }
        upPendingSigs.clear();
        statUploadPx += total;
    }

    // Sends the queued host->local pieces: in VRAM-free mode replays deferredUploads into bufVram lazily.
    void flushUploads()
    {
        if (!deferredUploads.empty())
        {
            // Replay deferred uploads into bufVram in exact chronological order, splitting batches on page overlap.
            for (const auto &rec : deferredUploads)
            {
                const PageSpan sp{rec.spanFirst, rec.spanCount};
                if (anyPage(upPages, sp) || upPixels + rec.pixels > 4u * 1024u * 1024u || upData.size() > 8u * 1024u * 1024u)
                    dispatchUploadBatch(false); // pageGen was already updated at addUpload time
                const uint32_t word = static_cast<uint32_t>(upData.size());
                upData.resize(upData.size() + (rec.data.size() + 3u) / 4u, 0u);
                if (!rec.data.empty())
                    std::memcpy(upData.data() + word, rec.data.data(), rec.data.size());
                const uint32_t seg[8] = {upPixels, (rec.psm & 0xFFu) | (rec.inBits << 8), rec.dbp, rec.dbw,
                                         rec.dsax | (rec.dsay << 16), rec.rrw, rec.firstPixel, word};
                upSegs.insert(upSegs.end(), seg, seg + 8);
                upPixels += rec.pixels;
                markPages(upPages, sp);
            }
            deferredUploads.clear();
            deferredUploadBytes = 0ull;
            dispatchUploadBatch(false);
            return;
        }
        dispatchUploadBatch(true);
    }

    // haven-local: 256-byte block content ids for an upload piece (see HavenNativeGl::blockContent).
    void havenUploadContent(uint32_t psm, uint32_t dbp, uint32_t dbw, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                            uint32_t rrh, uint32_t firstPixel, uint32_t pixels, const PageSpan &span, uint64_t sig)
    {
        const uint32_t n = std::min<uint32_t>(span.count, 512u);
        const uint64_t fresh = nativeGl.nextGen++ | 0x8000000000000000ull;
        const uint32_t planes = HavenNativeGl::havenPlaneMask(psm);
        ++nativeGl.vramEpoch;
        if (sig == 0u || rrw == 0u || rrh == 0u)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t base = ((span.first + i) & 511u) * 32u;
                for (uint32_t b = 0; b < 32u; ++b)
                {
                    auto &c = nativeGl.blockContent[base + b];
                    if (planes & 1u) c[0] = fresh;
                    if (planes & 2u) c[1] = fresh;
                    if (planes & 4u) c[2] = fresh;
                }
            }
            return;
        }
        const HavenGsAddr::Format fm = HavenGsAddr::format(psm);
        uint32_t bwid = 8u, bhei = 8u, perBlock = 64u;
        switch (fm.layout)
        {
        case HavenGsAddr::L32: case HavenGsAddr::LZ32: break;
        case HavenGsAddr::L8: bwid = 16u; bhei = 16u; perBlock = 256u; break;
        case HavenGsAddr::L4: bwid = 32u; bhei = 16u; perBlock = 512u; break;
        default: bwid = 16u; bhei = 8u; perBlock = 128u; break;
        }
        const uint32_t row0 = firstPixel / rrw;
        const uint32_t row1 = (firstPixel + pixels - 1u) / rrw;
        const uint32_t x0 = dsax, x1 = dsax + rrw - 1u;
        const uint32_t y0 = dsay + row0, y1 = dsay + row1;
        const uint32_t effDbw = std::max<uint32_t>(dbw, 1u);
        const uint64_t bCount = uint64_t(x1 / bwid - x0 / bwid + 1u) * uint64_t(y1 / bhei - y0 / bhei + 1u);
        if (!fm.valid || bCount > 4096u)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t base = ((span.first + i) & 511u) * 32u;
                for (uint32_t b = 0; b < 32u; ++b)
                {
                    auto &c = nativeGl.blockContent[base + b];
                    if (planes & 1u) c[0] = fresh;
                    if (planes & 2u) c[1] = fresh;
                    if (planes & 4u) c[2] = fresh;
                }
            }
            return;
        }
        const uint32_t bxStart = x0 / bwid, bxEnd = x1 / bwid;
        const uint32_t byStart = y0 / bhei, byEnd = y1 / bhei;
        for (uint32_t by = byStart; by <= byEnd; ++by)
        {
            const uint32_t py0 = by * bhei, py1 = py0 + bhei;
            const bool yFull = (py0 >= dsay) && (py1 <= dsay + rrh);
            for (uint32_t bx = bxStart; bx <= bxEnd; ++bx)
            {
                const uint32_t px0 = bx * bwid, px1 = px0 + bwid;
                const bool fullInTransfer = yFull && (px0 >= dsax) && (px1 <= dsax + rrw);
                bool firstTouch = false;
                if (fullInTransfer)
                {
                    const uint32_t bFirst = (py0 - dsay) * rrw + (px0 - dsax);
                    firstTouch = (firstPixel <= bFirst) && (firstPixel + pixels > bFirst);
                }
                const uint32_t blk = (HavenGsAddr::element(fm.layout, dbp, effDbw, px0, py0) / perBlock) & 16383u;
                const uint64_t relIdx = (static_cast<uint64_t>(by - dsay / bhei) << 16) | (bx - dsax / bwid);
                auto &c = nativeGl.blockContent[blk];
                for (uint32_t pl = 0; pl < 3u; ++pl)
                {
                    if (!(planes & (1u << pl)))
                        continue;
                    const uint64_t local = HavenNativeGl::havenMix64(HavenNativeGl::havenMix64(sig, relIdx), pl);
                    c[pl] = firstTouch ? local : HavenNativeGl::havenMix64(c[pl], local);
                }
            }
        }
    }

    // Queues `pixels` pixels of a host->local transfer starting at transfer pixel `firstPixel`; `data` holds
    // them packed at inBits each. Memory order is kept: CPU writes queued earlier go first, and a piece that
    // may touch the pages of a queued one sends the queue first (pieces of one dispatch run in any order).
    void addUpload(const uint8_t *vram, uint32_t psm, uint32_t dbp, uint32_t dbw, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                   uint32_t rrh, uint32_t firstPixel, uint32_t pixels, uint32_t inBits, const uint8_t *data, const PageSpan &span)
    {
        if (pixels == 0u)
            return;
        const size_t bytes = (static_cast<size_t>(pixels) * inBits + 7u) / 8u;
        uint64_t sig = 0;
        if (nativeGl.ready && span.count > 0u && span.count < 512u)
        {
            uint64_t h = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(psm) << 56) ^ (static_cast<uint64_t>(dbp) << 32) ^
                         (static_cast<uint64_t>(dbw) << 24) ^ inBits;
            auto mixw = [&](uint64_t v) { h ^= v; h *= 0xFF51AFD7ED558CCDull; h ^= h >> 32; };
            mixw((static_cast<uint64_t>(dsax) << 32) | dsay);
            mixw((static_cast<uint64_t>(rrw) << 32) | firstPixel);
            mixw((static_cast<uint64_t>(pixels) << 32) | (static_cast<uint64_t>(span.first) << 16) | span.count);
            size_t i = 0;
            for (; i + 8u <= bytes; i += 8u)
            {
                uint64_t v;
                std::memcpy(&v, data + i, 8);
                mixw(v);
            }
            uint64_t tail = 0;
            std::memcpy(&tail, data + i, bytes - i);
            mixw(tail ^ (static_cast<uint64_t>(bytes) << 40));
            sig = h | 1u;
            const auto it = upSigGen.find(sig);
            if (it == upSigGen.end())
                ++statUpNoSig;
            else if (!(dirty.empty() && !anyPage(upPages, span) && !anyPage(drawWritePages, span) &&
                       (nativeGl.vramFree ? !nativeGl.hasDirtySurfaceOnPages(span.first, span.count)
                                          : !nativeGl.spanOverlapsActive(span.first, span.count))))
                ++statUpBlocked;
            else
            {
                bool same = true;
                for (uint32_t k = 0; k < span.count && same; ++k)
                    same = nativeGl.pageGen[(span.first + k) & 511u] == it->second;
                if (same)
                {
                    statUpSkipPx += pixels;
                    return;
                }
                ++statUpGenMiss;
            }
        }
        if (nativeGl.vramFree)
        {
            if (!dirty.empty())
                flushWrites(vram);
            if (deferredUploadBytes + bytes > kMaxDeferredUploadBytes)
                flushUploads();
            const bool fullCover = (dsax == 0u && dsay == 0u && firstPixel == 0u && pixels == rrw * rrh);
            if (fullCover)
            {
                // Drop any older unsynced full-cover upload to the exact same region (100% overwritten by this one).
                for (auto it = deferredUploads.begin(); it != deferredUploads.end(); )
                {
                    if (it->fullCover && it->psm == psm && it->dbp == dbp && it->dbw == dbw &&
                        it->rrw == rrw && it->rrh == rrh)
                    {
                        deferredUploadBytes = (deferredUploadBytes >= it->data.size()) ? (deferredUploadBytes - it->data.size()) : 0ull;
                        it = deferredUploads.erase(it);
                    }
                    else ++it;
                }
            }
            DeferredUploadRec rec{};
            rec.psm = psm; rec.dbp = dbp; rec.dbw = dbw;
            rec.dsax = dsax; rec.dsay = dsay; rec.rrw = rrw; rec.rrh = rrh;
            rec.firstPixel = firstPixel; rec.pixels = pixels; rec.inBits = inBits;
            rec.spanFirst = span.first;
            rec.spanCount = span.count;
            rec.fullCover = fullCover;
            rec.data.assign(data, data + bytes);
            deferredUploadBytes += bytes;
            deferredUploads.push_back(std::move(rec));
            const uint64_t gen = nativeGl.nextGen++;
            const uint32_t nPages = std::min<uint32_t>(span.count, 512u);
            for (uint32_t k = 0; k < nPages; ++k)
                nativeGl.pageGen[(span.first + k) & 511u] = gen;
            if (sig != 0u)
            {
                if (upSigGen.size() > 65536u)
                    upSigGen.clear();
                upSigGen[sig] = gen;
            }
            havenUploadContent(psm, dbp, dbw, dsax, dsay, rrw, rrh, firstPixel, pixels, span, sig);
            return;
        }
        if (!dirty.empty() || anyPage(upPages, span) || upPixels + pixels > 4u * 1024u * 1024u || upData.size() > 8u * 1024u * 1024u)
            flushWrites(vram);
        const uint32_t word = static_cast<uint32_t>(upData.size());
        upData.resize(upData.size() + (bytes + 3u) / 4u, 0u);
        std::memcpy(upData.data() + word, data, bytes);
        const uint32_t seg[8] = {upPixels, (psm & 0xFFu) | (inBits << 8), dbp, dbw, dsax | (dsay << 16), rrw, firstPixel, word};
        upSegs.insert(upSegs.end(), seg, seg + 8);
        upPixels += pixels;
        markPages(upPages, span);
        if (sig != 0u)
            upPendingSigs.push_back(sig);
        if (nativeGl.ready)
            havenUploadContent(psm, dbp, dbw, dsax, dsay, rrw, rrh, firstPixel, pixels, span, sig);
    }

    void flushWrites(const uint8_t *vram)
    {
        flushUploads();
        if (dirty.empty())
            return;
        writeRecords.resize(dirty.size() * 4u);
        const uint64_t dirtyGen = nativeGl.ready ? nativeGl.nextGen++ : 0ull;
        for (size_t i = 0; i < dirty.size(); ++i)
        {
            const uint32_t w = dirty[i];
            if (nativeGl.ready)
            {
                nativeGl.pageGen[(w >> 11) & 511u] = dirtyGen;
                nativeGl.setPageFresh((w >> 11) & 511u, dirtyGen | 0x8000000000000000ull);
            }
            uint32_t value;
            std::memcpy(&value, vram + w * 4u, 4);
            writeRecords[i * 4 + 0] = w;
            writeRecords[i * 4 + 1] = value;
            writeRecords[i * 4 + 2] = mask[w];
            writeRecords[i * 4 + 3] = 0u;
            mask[w] = 0u;
        }
        const uint32_t count = static_cast<uint32_t>(dirty.size());
        dirty.clear();
        snapValid = false;
        stream(bufWrites, capWrites, writeRecords.data(), writeRecords.size() * 4u);
        gl.UseProgram(progWrite);
        bindCommon();
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 1, bufWrites);
        gl.Uniform1ui(uWriteCount, count);
        qBegin(kGWrite);
        gl.DispatchCompute((count + 63u) / 64u, 1, 1);
        barrier();
        qEnd();
        gpuWait(kTGpuOther);
        statWrites += count;
    }

    // Copies the pages of a span (all of memory by default) into the snapshot buffer.
    void snapshot(PageSpan span = PageSpan{0u, 512u})
    {
        gl.BindBuffer(HGL_COPY_READ_BUFFER, bufVram);
        gl.BindBuffer(HGL_COPY_WRITE_BUFFER, bufSnap);
        const uint32_t page = 8192u;
        const uint32_t first = span.first % 512u, count = std::min<uint32_t>(span.count, 512u);
        const uint32_t head = std::min(count, 512u - first);
        qBegin(kGSnap);
        // a compute copy: CopyBufferSubData took ~0.3 ms per call on a laptop RTX
        gl.UseProgram(progCopy);
        bindCommon();
        gl.Uniform1ui(uCopyFirst, first * (page / 4u));
        gl.Uniform1ui(uCopyCount, head * (page / 4u));
        gl.DispatchCompute((head * (page / 4u) + 255u) / 256u, 1, 1);
        if (count > head)
        {
            gl.Uniform1ui(uCopyFirst, 0u);
            gl.Uniform1ui(uCopyCount, (count - head) * (page / 4u));
            gl.DispatchCompute(((count - head) * (page / 4u) + 255u) / 256u, 1, 1);
        }
        barrier();
        qEnd();
        gpuWait(kTGpuOther);
        ++statSnapshots;
    }

    void binPrim(uint32_t index, const HavenGpuPrim &p)
    {
        const uint32_t tx0 = static_cast<uint32_t>(p.bx0) >> 4, tx1 = static_cast<uint32_t>(p.bx1) >> 4;
        const uint32_t ty0 = static_cast<uint32_t>(p.by0) >> 4, ty1 = static_cast<uint32_t>(p.by1) >> 4;
        const bool tri = p.type == 3u;
        for (uint32_t ty = ty0; ty <= ty1; ++ty)
        {
            for (uint32_t tx = tx0; tx <= tx1; ++tx)
            {
                if (tri && (tx1 > tx0 || ty1 > ty0))
                {
                    // Reject tiles where some edge weight is negative at every pixel centre (the weights are
                    // linear, so the corners bound them), with a margin far wider than float rounding.
                    const double x0 = std::max<double>(tx * 16u, p.bx0) + 0.5, x1 = std::min<double>(tx * 16u + 15u, p.bx1) + 0.5;
                    const double y0 = std::max<double>(ty * 16u, p.by0) + 0.5, y1 = std::min<double>(ty * 16u + 15u, p.by1) + 0.5;
                    const double s = static_cast<double>(p.winding) * static_cast<double>(p.invAbsDenom);
                    auto w0 = [&](double x, double y) { return ((double(p.fy1) - p.fy2) * (x - p.fx2) + (double(p.fx2) - p.fx1) * (y - p.fy2)) * s; };
                    auto w1 = [&](double x, double y) { return ((double(p.fy2) - p.fy0) * (x - p.fx2) + (double(p.fx0) - p.fx2) * (y - p.fy2)) * s; };
                    auto w2 = [&](double x, double y) { return 1.0 - w0(x, y) - w1(x, y); };
                    const double lim = -1.0e-4 - 1.0e-3;
                    auto allBelow = [&](auto &&w)
                    { return w(x0, y0) < lim && w(x1, y0) < lim && w(x0, y1) < lim && w(x1, y1) < lim; };
                    if (allBelow(w0) || allBelow(w1) || allBelow(w2))
                        continue;
                }
                const uint32_t t = ty * kHavenTileGrid + tx;
                if (tileCount[t]++ == 0u)
                    touched.push_back(t);
                tileRecords.push_back(t);
                tileRecords.push_back(index);
            }
        }
    }

    // why queued primitives were drawn (PS2X_GS_GPU_DEBUG=1 prints the counts)
    uint64_t flushWhy[48] = {};
    bool idleWaiting = false; // primitives have been queued while the GS thread ran dry since idleSince
    std::chrono::steady_clock::time_point idleSince{};
    // haven-local: same for the native GL hardware path (queued triangles in nativeGl.cmds / verts)
    bool nativeIdleWaiting = false;
    std::chrono::steady_clock::time_point nativeIdleSince{};
    void flushDraws(const uint8_t *vram, int why = 0)
    {
        HavenNativeGl::GlTimer glTimerFd_(nativeGl.tmGl[7]);
        flushWrites(vram);
        if (prims.empty())
            return;
        if (nativeGl.vramFree)
        {
            // Materialize only dirty GPU surfaces whose pages are read or written by this compute-GS batch.
            const std::bitset<512> touchedPages = drawWritePages | drawReadPages;
            if (nativeGl.passActive)
                nativeGl.flushVerts(gl);
            for (auto &kv : nativeGl.colorSurfaces)
            {
                auto &cs = kv.second;
                if (!cs.vramDirty) continue;
                bool hit = false;
                const uint32_t n = std::min<uint32_t>(cs.pageCount, 512u);
                for (uint32_t i = 0; i < n && !hit; ++i)
                    hit = touchedPages.test((cs.pageFirst + i) & 511u);
                if (hit)
                    nativeGl.storeColorSurface(gl, bufVram, bufSnap, bufTables, cs);
            }
            for (auto &kv : nativeGl.depthSurfaces)
            {
                auto &ds = kv.second;
                if (!ds.vramDirty) continue;
                bool hit = false;
                const uint32_t n = std::min<uint32_t>(ds.pageCount, 512u);
                for (uint32_t i = 0; i < n && !hit; ++i)
                    hit = touchedPages.test((ds.pageFirst + i) & 511u);
                if (hit)
                    nativeGl.storeDepthSurface(gl, bufVram, bufSnap, bufTables, ds);
            }
            nativeGl.passActive = false;
            nativeGl.activeColor = nullptr;
            nativeGl.activeDepth = nullptr;
        }
        else
        {
            nativeGl.endPass(gl, bufVram, bufSnap, bufTables);
        }
        ++flushWhy[static_cast<unsigned>(why) % 48u];
        idleWaiting = false;
        Timer binTimer(tms[kTBin]);
        // bin
        touched.clear();
        tileRecords.clear();
        for (uint32_t i = 0; i < prims.size(); ++i)
            binPrim(i, prims[i]);
        std::vector<uint32_t> &tiles = tileFirst; // reuse as offsets
        std::vector<uint32_t> tileData;
        tileData.reserve(touched.size() * 4u);
        uint32_t offset = 0;
        for (uint32_t t : touched)
        {
            tiles[t] = offset;
            tileData.push_back(t % kHavenTileGrid);
            tileData.push_back(t / kHavenTileGrid);
            tileData.push_back(offset);
            tileData.push_back(tileCount[t]);
            offset += tileCount[t];
        }
        tileList.resize(offset);
        for (size_t i = 0; i < tileRecords.size(); i += 2)
            tileList[tiles[tileRecords[i]]++] = tileRecords[i + 1]; // records are in primitive order per tile
        for (uint32_t t : touched)
            tileCount[t] = 0u;

        if (!touched.empty())
        {
            stream(bufPrims, capPrims, prims.data(), prims.size() * sizeof(HavenGpuPrim));
            stream(bufStates, capStates, states.data(), states.size() * sizeof(HavenGpuState));
            stream(bufTiles, capTiles, tileData.data(), tileData.size() * 4u);
            stream(bufList, capList, tileList.data(), tileList.size() * 4u);
            gl.UseProgram(progDraw);
            bindCommon();
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 1, bufPrims);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 2, bufStates);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 3, bufClut);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 4, bufTiles);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 6, bufList);
            qBegin(kGDraw);
            gl.DispatchCompute(static_cast<GLuint>(touched.size()), 1, 1);
            barrier();
            qEnd();
            gpuWait(kTGpuDraw);
            statTiles += touched.size();
        }
        ++statBatches;
        statPrims += prims.size();
        if (nativeGl.ready)
        {
            const uint64_t gen = nativeGl.nextGen++;
            for (uint32_t p = 0; p < 512u; ++p)
                if (drawWritePages.test(p))
                {
                    nativeGl.pageGen[p] = gen;
                    nativeGl.setPageFresh(p, gen | 0x8000000000000000ull);
                    if (nativeGl.vramFree)
                        nativeGl.invalidatePages(p, 1u);
                }
        }
        prims.clear();
        states.clear();
        stateIndex.clear();
        drawWritePages.reset();
        drawReadPages.reset();
        drawReadBlocks.reset();
        lastReadKey = ~0ull;
        drawFramePages.reset();
        drawDepthPages.reset();
        pageReadPages.reset();
        drawRects.clear();
        readRects.clear();
        snapValid = false;
        batchUsesSnap = false;
        haveTarget = false;
    }

    // Zero-readback direct GPU presentation: decode display buffer(s) straight from bufVram into a
    // triple-buffered shared GL_TEXTURE_2D that raylib's main window draws directly (0 bytes PCIe readback!).
    bool captureDirectPresent(const GSPresentationRequest &request)
    {
        const GSPmodeState pmode = decodePmode(request.pmode);
        const GSSmode2State smode2 = decodeSMode2(request.smode2);
        const GSFrameReg df1 = decodeDisplayFrame(request.dispfb1);
        const GSFrameReg df2 = decodeDisplayFrame(request.dispfb2);
        const GSDisplayReadOrigin o1 = decodeDisplayReadOrigin(request.dispfb1);
        const GSDisplayReadOrigin o2 = decodeDisplayReadOrigin(request.dispfb2);
        uint32_t w1 = 0u, h1 = 0u, w2 = 0u, h2 = 0u;
        decodeDisplaySize(request.display1, w1, h1);
        decodeDisplaySize(request.display2, w2, h2);
        const bool lineDbl = smode2.interlaced && smode2.frameMode;
        if (lineDbl)
        {
            h1 = std::max<uint32_t>(1u, h1 / 2u);
            h2 = std::max<uint32_t>(1u, h2 / 2u);
        }
        const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, df1);
        const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, df2);
        if (!valid1 && !valid2)
            return false;

        GSFrameReg s1 = df1, s2 = df2;
        uint32_t ox1 = o1.x, oy1 = o1.y, ox2 = o2.x, oy2 = o2.y;
        if (valid1 && !valid2 && request.hasPreferredSource && request.preferredDestFbp == df1.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != df1.fbp))
        {
            s1 = request.preferredSource;
            ox1 = 0u; oy1 = 0u;
        }
        else if (!valid1 && valid2 && request.hasPreferredSource && request.preferredDestFbp == df2.fbp &&
                 (request.preferredSource.fbw != 0u || request.preferredSource.fbp != df2.fbp))
        {
            s2 = request.preferredSource;
            ox2 = 0u; oy2 = 0u;
        }

        const uint32_t outW = std::min<uint32_t>(kHostFrameWidth, (valid1 && valid2) ? std::max(w1, w2) : (valid1 ? w1 : w2));
        const uint32_t rawH = (valid1 && valid2) ? std::max(h1, h2) : (valid1 ? h1 : h2);
        const uint32_t outH = std::min<uint32_t>(kHostFrameHeight, lineDbl ? rawH * 2u : rawH);
        if (outW == 0u || outH == 0u)
            return false;

        // haven-local (#6): Check if all active display CRT(s) are live GPU-resident ColorSurfaces!
        // If so, present straight from ColorSurface::texColor with ZERO progStore and ZERO bufVram reads!
        const uint32_t fbp1Blk = GSInternal::framePageBaseToBlock(s1.fbp);
        const uint32_t fbw1 = std::max<uint32_t>(s1.fbw, 1u);
        const uint32_t fbp2Blk = GSInternal::framePageBaseToBlock(s2.fbp);
        const uint32_t fbw2 = std::max<uint32_t>(s2.fbw, 1u);
        HavenNativeGl::ColorSurface *cs1 = (nativeGl.vramFree && valid1)
            ? nativeGl.findValidColorSurface(fbp1Blk, fbw1, s1.psm, ox1 + std::min(outW, w1), oy1 + std::min(rawH, h1))
            : nullptr;
        HavenNativeGl::ColorSurface *cs2 = (nativeGl.vramFree && valid2)
            ? nativeGl.findValidColorSurface(fbp2Blk, fbw2, s2.psm, ox2 + std::min(outW, w2), oy2 + std::min(rawH, h2))
            : nullptr;
        const bool canDirectSurfacePresent = nativeGl.vramFree && (!valid1 || cs1 != nullptr) && (!valid2 || cs2 != nullptr);

        if (canDirectSurfacePresent)
        {
            if (nativeGl.passActive)
                nativeGl.flushVerts(gl);
        }
        else
        {
            // Fallback: ensure bufVram has the latest pixels for the display surfaces.
            if (valid1)
            {
                const PageSpan sp1 = pageSpan(fbp1Blk, fbw1, s1.psm, ox1, oy1, ox1 + std::max<uint32_t>(w1, 1u) - 1u, oy1 + std::max<uint32_t>(h1, 1u) - 1u);
                nativeGl.materializePages(gl, bufVram, bufSnap, bufTables, sp1.first, sp1.count);
            }
            if (valid2)
            {
                const PageSpan sp2 = pageSpan(fbp2Blk, fbw2, s2.psm, ox2, oy2, ox2 + std::max<uint32_t>(w2, 1u) - 1u, oy2 + std::max<uint32_t>(h2, 1u) - 1u);
                nativeGl.materializePages(gl, bufVram, bufSnap, bufTables, sp2.first, sp2.count);
            }
            flushUploads();
        }

        const int cur = presentNext;
        presentNext = (presentNext + 1) % kPresentSlots;
        GLsync oldFence = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
            oldFence = presentFence[cur];
            if (g_havenDirectPresent.fence == oldFence)
                g_havenDirectPresent.fence = nullptr;
            presentFence[cur] = nullptr;
        }
        if (oldFence)
        {
            gl.ClientWaitSync(oldFence, HGL_SYNC_FLUSH_COMMANDS_BIT, 100000000ull);
            gl.DeleteSync(oldFence);
        }

        const uint32_t flags = (valid1 ? 1u : 0u) | (valid2 ? 2u : 0u) | (lineDbl ? 4u : 0u) |
                               (pmode.mmod ? 8u : 0u) | (pmode.slbg ? 16u : 0u);
        uint32_t presW = outW, presH = outH;
        if (canDirectSurfacePresent)
        {
            const float sc = nativeGl.curResScale;
            const float scXg = nativeGl.curResScaleX; // Item #15: wider than 4:3
            presW = HavenNativeGl::scaleDim(outW, scXg);
            presH = lineDbl ? (HavenNativeGl::scaleDim(rawH, sc) * 2u) : HavenNativeGl::scaleDim(outH, sc);
            ensurePresentTex(cur, presW, presH);
            const float scX1 = cs1 ? (static_cast<float>(cs1->scaledW) / static_cast<float>(std::max(cs1->w, 1u))) : scXg;
            const float scY1 = cs1 ? (static_cast<float>(cs1->scaledH) / static_cast<float>(std::max(cs1->h, 1u))) : sc;
            const float scX2 = cs2 ? (static_cast<float>(cs2->scaledW) / static_cast<float>(std::max(cs2->w, 1u))) : scXg;
            const float scY2 = cs2 ? (static_cast<float>(cs2->scaledH) / static_cast<float>(std::max(cs2->h, 1u))) : sc;
            const uint32_t sOx1 = HavenNativeGl::scaleDim(ox1, scX1) - (ox1 == 0u ? 1u : 0u);
            const uint32_t sOy1 = HavenNativeGl::scaleDim(oy1, scY1) - (oy1 == 0u ? 1u : 0u);
            const uint32_t sOx2 = HavenNativeGl::scaleDim(ox2, scX2) - (ox2 == 0u ? 1u : 0u);
            const uint32_t sOy2 = HavenNativeGl::scaleDim(oy2, scY2) - (oy2 == 0u ? 1u : 0u);
            const uint32_t sW1 = HavenNativeGl::scaleDim(w1, scX1);
            const uint32_t sH1 = HavenNativeGl::scaleDim(h1, scY1);
            const uint32_t sW2 = HavenNativeGl::scaleDim(w2, scX2);
            const uint32_t sH2 = HavenNativeGl::scaleDim(h2, scY2);
            const int rtMode = havenGfxSettings().rayTracingMode.load(std::memory_order_relaxed);
            HavenNativeGl::ColorSurface *rtCs = cs1 ? cs1 : cs2;
            HavenNativeGl::DepthSurface *ds1 = (rtMode > 0 && rtCs) ? nativeGl.findDepthForColor(rtCs) : nullptr;
            if (rtMode > 0 && !ds1)
            {
                static bool s_loggedNoDepth = false;
                if (!s_loggedNoDepth)
                {
                    s_loggedNoDepth = true;
                    std::fprintf(stderr, "[haven-rt] depth surface unavailable (rtCs=%p depthSurfaces=%zu)\n",
                                 static_cast<const void *>(rtCs), nativeGl.depthSurfaces.size());
                }
            }
            const bool doSsrt = (rtMode > 0 && ds1 != nullptr && ssrt.init(gl));
            const GLuint presDstTex = doSsrt ? ssrt.prepareSrcTex(gl, presW, presH) : texPresent[cur];

            gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
            gl.UseProgram(progPresentDirect);
            if (cs1)
            {
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.BindTexture(HGL_TEXTURE_2D, cs1->texColor);
            }
            if (cs2)
            {
                gl.ActiveTexture(HGL_TEXTURE1);
                gl.BindTexture(HGL_TEXTURE_2D, cs2->texColor);
            }
            gl.BindImageTexture(0, presDstTex, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
            gl.Uniform4ui(uPresDirDisp1, s1.psm, (sOx1 & 0xFFFFu) | (sOy1 << 16), 0u, 0u);
            gl.Uniform4ui(uPresDirDisp2, s2.psm, (sOx2 & 0xFFFFu) | (sOy2 << 16), 0u, 0u);
            gl.Uniform4ui(uPresDirDim, presW, presH, (sW1 & 0xFFFFu) | (sH1 << 16), (sW2 & 0xFFFFu) | (sH2 << 16));
            gl.Uniform4ui(uPresDirMode, flags, request.bgcolor, pmode.alp, 0u);
            {
                HavenNativeGl::GpuProfScope gpPres_(nativeGl, gl, 10);
                gl.DispatchCompute((presW + 15u) / 16u, (presH + 15u) / 16u, 1u);
            }
            if (doSsrt)
            {
                gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                const float invDw = 1.0f / static_cast<float>(ds1->scaledW);
                const float invDh = 1.0f / static_cast<float>(ds1->scaledH);
                const uint32_t rtOx = cs1 ? sOx1 : sOx2;
                const uint32_t rtOy = cs1 ? sOy1 : sOy2;
                const uint32_t rtW  = cs1 ? sW1  : sW2;
                const uint32_t rtH  = cs1 ? sH1  : sH2;
                ssrt.run(gl, texPresent[cur], ds1->texDepth, presW, presH,
                         static_cast<float>(rtOx) * invDw,
                         static_cast<float>(rtOy) * invDh,
                         static_cast<float>(rtW)  * invDw,
                         static_cast<float>(rtH)  * invDh,
                         rtMode);
            }
            ++nativeGl.statDirectPresent;
        }
        else
        {
            ensurePresentTex(cur, outW, outH);
            gl.UseProgram(progPresent);
            bindCommon();
            gl.BindImageTexture(0, texPresent[cur], 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
            gl.Uniform4ui(uPresDisp1, fbp1Blk, fbw1, s1.psm, (ox1 & 0xFFFFu) | (oy1 << 16));
            gl.Uniform4ui(uPresDisp2, fbp2Blk, fbw2, s2.psm, (ox2 & 0xFFFFu) | (oy2 << 16));
            gl.Uniform4ui(uPresDim, outW, outH, (w1 & 0xFFFFu) | (h1 << 16), (w2 & 0xFFFFu) | (h2 << 16));
            gl.Uniform4ui(uPresMode, flags, request.bgcolor, pmode.alp, 0u);
            gl.DispatchCompute((outW + 15u) / 16u, (outH + 15u) / 16u, 1u);
        }
        gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        nativeGl.gpuTsFrameMark(gl); // haven-local: PS2X_GL_GPUTIME frame marker
        bool hudWorld = false, hudOk = false;
        if (havenGfxSettings().hdrActive.load(std::memory_order_relaxed) != 0)
            hudOk = uploadHudMask(cur, valid1 ? s1.fbp : s2.fbp, hudWorld);
        GLsync f = gl.FenceSync(HGL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
        gl.Flush();

        {
            std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
            presentFence[cur] = f;
            if (g_havenDirectPresent.texId != 0u && g_havenDirectPresent.texId != texPresent[cur])
            {
                g_havenDirectPresent.prevTexId = g_havenDirectPresent.texId;
                g_havenDirectPresent.prevWidth = g_havenDirectPresent.width;
                g_havenDirectPresent.prevHeight = g_havenDirectPresent.height;
            }
            g_havenDirectPresent.texId = texPresent[cur];
            g_havenDirectPresent.fence = f;
            g_havenDirectPresent.width = presW;
            g_havenDirectPresent.height = presH;
            ++g_havenDirectPresent.seq;
            g_havenDirectPresent.pubTime = std::chrono::steady_clock::now();
            g_havenDirectPresent.hudTex = hudOk ? texHud[cur] : 0u;
            g_havenDirectPresent.hudWorld = hudWorld;
            const float hudX = static_cast<float>(valid1 ? ox1 : ox2), hudY = static_cast<float>(valid1 ? oy1 : oy2);
            g_havenDirectPresent.hudRect[0] = hudX / HavenHudMasks::kW;
            g_havenDirectPresent.hudRect[1] = hudY / HavenHudMasks::kH;
            g_havenDirectPresent.hudRect[2] = (hudX + static_cast<float>(outW)) / HavenHudMasks::kW;
            g_havenDirectPresent.hudRect[3] = (hudY + static_cast<float>(rawH)) / HavenHudMasks::kH;
        }
        g_havenDirectPresent.ready.notify_one();
        qPoll();
        return true;
    }

    // Vblank capture without waiting for the GPU: copy local memory into a capture buffer now, and hand back
    // the previous capture (one frame older), whose copy has finished meanwhile. Returns false when there is
    // no previous capture yet.
    bool captureAsync(const GSPresentationRequest &display, std::vector<uint8_t> &dst, GSPresentationRequest &shown)
    {
        Timer t(tms[kTReadback]);
        const int cur = captureNext, prev = captureNext ^ 1;
        gl.BindBuffer(HGL_COPY_READ_BUFFER, bufVram);
        gl.BindBuffer(HGL_COPY_WRITE_BUFFER, bufCapture[cur]);
        qBegin(kGRead);
        gl.CopyBufferSubData(HGL_COPY_READ_BUFFER, HGL_COPY_WRITE_BUFFER, 0, 0, GSMem::MEMORY_SIZE);
        qEnd();
        if (captureFence[cur])
            gl.DeleteSync(captureFence[cur]);
        captureFence[cur] = gl.FenceSync(HGL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        captureDisplay[cur] = display;
        gl.Flush();
        captureNext = prev;
        if (!captureFence[prev])
            return false;
        gl.ClientWaitSync(captureFence[prev], HGL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        gl.DeleteSync(captureFence[prev]);
        captureFence[prev] = nullptr;
        dst.resize(GSMem::MEMORY_SIZE);
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufCapture[prev]);
        gl.GetBufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, GSMem::MEMORY_SIZE, dst.data());
        shown = captureDisplay[prev];
        ++statReadbacks;
        qPoll();
        return true;
    }

    void readback(uint8_t *dst)
    {
        Timer t(tms[kTReadback]);
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufVram);
        qBegin(kGRead);
        gl.GetBufferSubData(HGL_SHADER_STORAGE_BUFFER, 0, GSMem::MEMORY_SIZE, dst);
        qEnd();
        qPoll();
        ++statReadbacks;
    }

    uint32_t addState(const HavenGpuState &s)
    {
        if (!states.empty() && states.back() == s)
            return static_cast<uint32_t>(states.size() - 1u);
        auto it = stateIndex.find(s);
        if (it != stateIndex.end())
            return it->second;
        const uint32_t index = static_cast<uint32_t>(states.size());
        states.push_back(s);
        stateIndex.emplace(s, index);
        return index;
    }

    void printStats()
    {
        if (!havenGpuDebug())
            return;
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - statSince).count();
        static const double interval = std::getenv("PS2X_GS_GPU_STATS_SECS") ? std::atof(std::getenv("PS2X_GS_GPU_STATS_SECS")) : 2.0;
        if (secs < interval)
            return;
        std::fprintf(stderr, "[haven-gpu] per s: batches %.0f prims %.0f (%.1f/batch) tiles %.0f cpu-writes %.0f upload-px %.0f (identical, skipped %.0f; pieces new %.0f gen-changed %.0f blocked %.0f) clut %.0f readbacks %.0f snapshots %.0f\n",
                     statBatches / secs, statPrims / secs, statBatches ? double(statPrims) / statBatches : 0.0, statTiles / secs,
                     statWrites / secs, statUploadPx / secs, statUpSkipPx / secs, statUpNoSig / secs, statUpGenMiss / secs, statUpBlocked / secs, statClut / secs, statReadbacks / secs, statSnapshots / secs);
        std::fprintf(stderr, "[haven-gpu] GS thread ms per s: submit %.0f clut %.0f transfer %.0f upload %.0f clear %.0f writevram %.0f "
                             "capture %.0f idle-flush %.0f | inside: readback %.0f bin+send %.0f gpu-draw %.0f gpu-other %.0f\n",
                     tms[kTSubmit] / secs, tms[kTClut] / secs, tms[kTTransfer] / secs, tms[kTUpload] / secs, tms[kTClear] / secs,
                     tms[kTWrite] / secs, tms[kTCapture] / secs, tms[kTIdle] / secs, tms[kTReadback] / secs, tms[kTBin] / secs,
                     tms[kTGpuDraw] / secs, tms[kTGpuOther] / secs);
        {
            // haven-local: CPU time the GS thread really used (includes driver work and any spinning fence waits)
#ifdef CLOCK_THREAD_CPUTIME_ID
            static double lastCpuMs = -1.0;
            timespec ts{};
            if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
            {
                const double cpuMs = ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
                if (lastCpuMs >= 0.0)
                    std::fprintf(stderr, "[haven-gpu] GS thread CPU time %.0f ms per s\n", (cpuMs - lastCpuMs) / secs);
                lastCpuMs = cpuMs;
            }
#endif
        }
        {
            std::string why = "[haven-gpu] batch flushes per s by reason:";
            for (int i = 0; i < 48; ++i)
                if (flushWhy[i])
                {
                    why += " " + std::to_string(i) + "=" + std::to_string(static_cast<long long>(flushWhy[i] / secs));
                    flushWhy[i] = 0;
                }
            std::fprintf(stderr, "%s\n", why.c_str());
        }
        qPoll();
        std::fprintf(stderr, "[haven-gpu] GPU ms per s (count): draw %.1f (%llu) writes %.1f (%llu) snapshots %.1f (%llu) clut %.1f (%llu) "
                             "copies %.1f (%llu) clears %.1f (%llu) readback %.1f (%llu)\n",
                     gms[kGDraw] / secs, (unsigned long long)gcount[kGDraw], gms[kGWrite] / secs, (unsigned long long)gcount[kGWrite],
                     gms[kGSnap] / secs, (unsigned long long)gcount[kGSnap], gms[kGClut] / secs, (unsigned long long)gcount[kGClut],
                     gms[kGL2L] / secs, (unsigned long long)gcount[kGL2L], gms[kGClear] / secs, (unsigned long long)gcount[kGClear],
                     gms[kGRead] / secs, (unsigned long long)gcount[kGRead]);
        for (int i = 0; i < kGCount; ++i)
        {
            gms[i] = 0.0;
            gcount[i] = 0;
        }
        statBatches = statPrims = statWrites = statReadbacks = statClut = statTiles = statSnapshots = statSnapshotPrims = statUploadPx = 0;
        statUpSkipPx = statUpNoSig = statUpGenMiss = statUpBlocked = 0;
        for (double &t : tms)
            t = 0.0;
        nativeGl.gpuTsPoll(gl);
        {
            // haven-local: NVIDIA video memory (GL_NVX_gpu_memory_info). Evictions mean VRAM is overcommitted and the
            // driver is paging textures / targets over PCIe, which makes every frame slow on the GPU.
            static bool nvxOk = true;
            static GLint lastEvictCount = -1;
            if (nvxOk)
            {
                while (gl.GetError() != HGL_NO_ERROR) {}
                GLint totalKb = 0, availKb = 0, evictCount = 0, evictKb = 0;
                gl.GetIntegerv(0x9048, &totalKb);    // GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX
                gl.GetIntegerv(0x9049, &availKb);    // GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX
                gl.GetIntegerv(0x904A, &evictCount); // GPU_MEMORY_INFO_EVICTION_COUNT_NVX
                gl.GetIntegerv(0x904B, &evictKb);    // GPU_MEMORY_INFO_EVICTED_MEMORY_NVX
                if (gl.GetError() != HGL_NO_ERROR || totalKb <= 0)
                    nvxOk = false;
                else
                {
                    std::fprintf(stderr, "[haven-gl] VRAM: %d MB free of %d MB, evictions %d (+%d), evicted %d MB total\n",
                                 availKb / 1024, totalKb / 1024, evictCount,
                                 lastEvictCount >= 0 ? evictCount - lastEvictCount : 0, evictKb / 1024);
                    lastEvictCount = evictCount;
                }
            }
        }
        nativeGl.printStats(secs);
        statSince = now;
    }
};

namespace
{
    HavenGsGpu *s_havenWriteSink = nullptr;
    std::array<void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), 64> s_havenOrigWrite{};

    // m_writeVramFuncs while the GPU renderer runs: write m_vram as before and remember which bits changed.
    template <uint32_t Psm>
    void havenRecordedWrite(uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        const HavenGsAddr::Format f = HavenGsAddr::format(Psm);
        if (!f.valid || !s_havenWriteSink)
        {
            s_havenOrigWrite[Psm](vram, bp, bw, x, y, value);
            return;
        }
        // same result as GSMem's writer (checked for every storage mode), with the address computed once
        const uint32_t bit = HavenGsAddr::bitAddress(f, bp, bw, x, y);
        uint32_t word;
        std::memcpy(&word, vram + ((bit >> 5) << 2), 4);
        const uint32_t mask = (f.bits == 32 ? 0xFFFFFFFFu : ((1u << f.bits) - 1u)) << (bit & 31u);
        word = (word & ~mask) | ((value << (bit & 31u)) & mask);
        std::memcpy(vram + ((bit >> 5) << 2), &word, 4);
        s_havenWriteSink->markBits(bit, f.bits);
    }

    template <size_t... I>
    constexpr std::array<void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), 64> havenRecordedTable(std::index_sequence<I...>)
    {
        return {{&havenRecordedWrite<static_cast<uint32_t>(I)>...}};
    }
}

void GSCpuBackend::HavenEnableGpu(std::function<bool()> makeCurrent, void *(*getProc)(const char *))
{
    m_havenMakeCurrent = std::move(makeCurrent);
    m_havenGetProc = getProc;
}

void GSCpuBackend::HavenSetClutState(const uint16_t *clut, const uint32_t *cbp)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::memcpy(m_clut.data(), clut, sizeof(uint16_t) * 512u);
    m_clutCbp[0] = cbp[0];
    m_clutCbp[1] = cbp[1];
    m_clutGeneration = nextClutGeneration();
    m_havenNeedUpload.store(true);
}

void GSCpuBackend::HavenGpuReadbackRequest() const
{
    if (!m_async || !m_havenMakeCurrent)
        return;
    Command command;
    command.kind = Command::Kind::HavenReadback;
    const_cast<GSCpuBackend *>(this)->Enqueue(std::move(command));
}

void GSCpuBackend::HavenGpuStart()
{
    m_havenGpuFailed = true; // until it works
    if (!m_vram || !m_havenMakeCurrent || !m_havenGetProc)
        return;
    std::lock_guard<std::mutex> lock(m_mutex);
    WaitInFlightUnlocked();
    FlushPendingUnlocked(FlushReason::Other);
    if (!m_havenMakeCurrent())
    {
        std::cerr << "[haven-gpu] could not make the OpenGL context current; drawing on the CPU" << std::endl;
        return;
    }
    auto gpu = std::make_unique<HavenGsGpu>();
    if (!gpu->init(m_havenGetProc, m_vram, m_clut.data()))
    {
        std::cerr << "[haven-gpu] OpenGL renderer unavailable; drawing on the CPU" << std::endl;
        return;
    }
    s_havenOrigWrite = m_writeVramFuncs;
    s_havenWriteSink = gpu.get();
    static constexpr auto recorded = havenRecordedTable(std::make_index_sequence<64>{});
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
        m_writeVramFuncs[i] = recorded[i];
    m_havenNeedUpload.store(false);
    m_havenGpu = gpu.release(); // GL objects live as long as the context; never freed from another thread
    m_havenGpuFailed = false;
    std::cerr << "[haven-gpu] GS drawing on the GPU" << std::endl;
}

void GSCpuBackend::HavenGpuIdleFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    HavenGsGpu::Timer t(m_havenGpu->tms[HavenGsGpu::kTIdle]);
    // The GS thread runs dry many times per frame now that it keeps up; drawing every time it does split the
    // frame into tens of thousands of tiny batches (each a dispatch). Only draw what is queued once enough has
    // piled up or it has waited a while - anything that reads memory (vblank capture, readbacks) draws first.
    HavenGsGpu &g = *m_havenGpu;
    static const size_t minPrims = std::getenv("PS2X_GS_GPU_IDLE_PRIMS") ? std::strtoul(std::getenv("PS2X_GS_GPU_IDLE_PRIMS"), nullptr, 10) : 2048u;
    static const double maxWaitUs = std::getenv("PS2X_GS_GPU_IDLE_US") ? std::atof(std::getenv("PS2X_GS_GPU_IDLE_US")) : 2000.0;
    const auto now = std::chrono::steady_clock::now();
    if (!g.prims.empty())
    {
        if (!g.idleWaiting)
        {
            g.idleWaiting = true;
            g.idleSince = now;
        }
        if (g.prims.size() >= minPrims || std::chrono::duration<double, std::micro>(now - g.idleSince).count() >= maxWaitUs)
        {
            g.flushDraws(m_vram, 21);
            g.gl.Flush();
        }
    }
    else if (!g.nativeGl.vramFree || !g.dirty.empty())
        g.flushWrites(m_vram);
    // haven-local: the native path used to draw everything queued every time the GS thread ran dry, which in the
    // max-settings throne-room cutscene was ~1000 tiny flushes per frame (~33k/s, each a VBO re-upload and a full
    // GL state setup) and kept the GPU at ~30 fps. Now it only draws once enough is queued or it has waited a
    // while (PS2X_GL_IDLE_VERTS / PS2X_GL_IDLE_US); pass changes, texture copies and presentation still draw first.
    static const size_t minVerts = std::getenv("PS2X_GL_IDLE_VERTS") ? std::strtoul(std::getenv("PS2X_GL_IDLE_VERTS"), nullptr, 10) : 30000u;
    static const double maxNativeWaitUs = std::getenv("PS2X_GL_IDLE_US") ? std::atof(std::getenv("PS2X_GL_IDLE_US")) : 2000.0;
    if (!(g.nativeGl.passActive && !g.nativeGl.cmds.empty()))
        g.nativeIdleWaiting = false;
    else if (!g.nativeIdleWaiting)
    {
        g.nativeIdleWaiting = true;
        g.nativeIdleSince = now;
    }
    if (g.nativeGl.passActive && !g.nativeGl.cmds.empty() &&
        (g.nativeGl.verts.size() >= minVerts ||
         std::chrono::duration<double, std::micro>(now - g.nativeIdleSince).count() >= maxNativeWaitUs))
    {
        g.nativeIdleWaiting = false;
        g.nativeGl.flushVerts(g.gl);
        g.gl.Flush();
    }
    g.printStats();
}

namespace
{
    bool havenCpuUpload()
    {
        static const bool on = []() { const char *v = std::getenv("PS2X_GS_GPU_UPLOAD"); return v && v[0] == '0'; }();
        return on;
    }

    // Calls f(block) for every 256-byte block the rectangle of a buffer occupies (stops when f returns true).
    // Large or odd rectangles fall back to every block of their pages.
    template <typename F>
    bool havenEachBlock(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, F &&f)
    {
        const HavenGsAddr::Format fm = HavenGsAddr::format(psm);
        uint32_t bwid = 8u, bhei = 8u, perBlock = 64u;
        switch (fm.layout)
        {
        case HavenGsAddr::L32: case HavenGsAddr::LZ32: break;
        case HavenGsAddr::L8: bwid = 16u; bhei = 16u; perBlock = 256u; break;
        case HavenGsAddr::L4: bwid = 32u; bhei = 16u; perBlock = 512u; break;
        default: bwid = 16u; bhei = 8u; perBlock = 128u; break;
        }
        const uint64_t count = uint64_t(x1 / bwid - x0 / bwid + 1u) * uint64_t(y1 / bhei - y0 / bhei + 1u);
        if (!fm.valid || bw == 0u || x1 < x0 || y1 < y0 || count > 4096u)
        {
            const PageSpan span = pageSpan(bp, bw, psm, x0, y0, std::max(x0, x1), std::max(y0, y1));
            for (uint32_t i = 0; i < span.count; ++i)
                for (uint32_t b = 0; b < 32u; ++b)
                    if (f(((span.first + i) % 512u) * 32u + b))
                        return true;
            return false;
        }
        for (uint32_t y = y0 - y0 % bhei; y <= y1; y += bhei)
            for (uint32_t x = x0 - x0 % bwid; x <= x1; x += bwid)
                if (f(HavenGsAddr::element(fm.layout, bp, bw, x, y) / perBlock))
                    return true;
        return false;
    }

    PageSpan havenTexturePages(const GSDrawState &state)
    {
        const auto &ctx = state.context;
        const auto &tex = ctx.tex0;
        const uint32_t extentU = (ctx.clamp & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureWidth, 1u);
        const uint32_t extentV = ((ctx.clamp >> 2) & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureHeight, 1u);
        return pageSpan(tex.tbp0, tex.tbw, tex.psm, 0u, 0u, extentU - 1u, extentV - 1u);
    }

    bool havenMakeState(const GSDrawState &state, HavenGpuState &s, uint32_t clutSlot)
    {
        const auto &ctx = state.context;
        std::memset(&s, 0, sizeof(s));
        s.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        s.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        s.fpsm = ctx.frame.psm;
        s.fbmsk = ctx.frame.fbmsk;
        s.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        s.zpsm = ctx.zbuf.psm;
        s.zmask = ctx.zbuf.zmask ? 1u : 0u;
        s.ztest = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        s.scx0 = ctx.scissor.x0;
        s.scx1 = ctx.scissor.x1;
        s.scy0 = ctx.scissor.y0;
        s.scy1 = ctx.scissor.y1;
        s.flags = (state.prim.iip ? kHavenF_IIP : 0u) | (state.prim.fge ? kHavenF_FGE : 0u) | (state.prim.abe ? kHavenF_ABE : 0u) |
                  (state.pabe ? kHavenF_PABE : 0u) | (((ctx.fba & 1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24) ? kHavenF_FBA : 0u);
        s.alphaReg = static_cast<uint32_t>(ctx.alpha & 0xFFu) | (static_cast<uint32_t>((ctx.alpha >> 32) & 0xFFu) << 8);
        s.testReg = static_cast<uint32_t>(ctx.test & 0xFFFFu);
        if (state.prim.fge)
            s.fogcol = havenPack(state.fogR, state.fogG, state.fogB, 0);
        if (state.prim.tme)
        {
            const auto &tex = ctx.tex0;
            s.flags |= kHavenF_TME | (state.prim.fst ? kHavenF_FST : 0u) | (state.linearFilter ? kHavenF_LINEAR : 0u);
            s.tbp0 = tex.tbp0;
            s.tbw = tex.tbw;
            s.tpsm = tex.psm;
            s.tcctfx = (tex.tcc ? 1u : 0u) | (static_cast<uint32_t>(tex.tfx) << 8);
            s.wrapUV = static_cast<uint32_t>(ctx.clamp & 0xFu);
            s.minU = static_cast<uint32_t>((ctx.clamp >> 4) & 0x3FFu);
            s.maxU = static_cast<uint32_t>((ctx.clamp >> 14) & 0x3FFu);
            s.minV = static_cast<uint32_t>((ctx.clamp >> 24) & 0x3FFu);
            s.maxV = static_cast<uint32_t>((ctx.clamp >> 34) & 0x3FFu);
            s.texW = state.textureWidth;
            s.texH = state.textureHeight;
            s.texa = state.texa.ta0 | (state.texa.aem ? 0x100u : 0u) | (static_cast<uint32_t>(state.texa.ta1) << 16);
            if (isFourBitIndexedPsm(tex.psm) || isEightBitIndexedPsm(tex.psm))
            {
                s.cpsm = tex.cpsm;
                s.csm = tex.csm;
                s.csa = tex.csa;
                s.clutSlot = clutSlot;
            }
        }
        return true;
    }
}

namespace
{
    using HavenRect = std::array<int, 4>; // x0, y0, x1, y1 inclusive

    bool havenRectsMeet(const HavenRect &a, const HavenRect &b)
    {
        return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3];
    }

    bool havenAnyMeets(const std::vector<HavenRect> &list, const HavenRect &r)
    {
        for (const HavenRect &q : list)
            if (havenRectsMeet(q, r))
                return true;
        return false;
    }

    void havenAddRect(std::vector<HavenRect> &list, const HavenRect &r)
    {
        if (list.size() >= 256u)
        {
            HavenRect u = list[0];
            for (const HavenRect &q : list)
                u = {std::min(u[0], q[0]), std::min(u[1], q[1]), std::max(u[2], q[2]), std::max(u[3], q[3])};
            list.assign(1, u);
        }
        list.push_back(r);
    }

    // Pixels a primitive can write: its vertices' box, clipped to the scissor.
    HavenRect havenDrawRect(const GSPrimitiveBatch &batch)
    {
        const auto &ctx = batch.state.context;
        if (batch.state.prim.type == GS_PRIM_SPRITE)
        {
            // exactly the pixels DrawSprite covers
            const int ofx = ctx.xyoffset.ofx >> 4, ofy = ctx.xyoffset.ofy >> 4;
            int x0 = static_cast<int>(batch.vertices[0].x) - ofx, y0 = static_cast<int>(batch.vertices[0].y) - ofy;
            int x1 = static_cast<int>(batch.vertices[1].x) - ofx, y1 = static_cast<int>(batch.vertices[1].y) - ofy;
            if (x0 > x1)
                std::swap(x0, x1);
            if (y0 > y1)
                std::swap(y0, y1);
            const int ux1 = x0 + std::max(1, x1 - x0) - 1, uy1 = y0 + std::max(1, y1 - y0) - 1;
            return {std::max<int>(x0, ctx.scissor.x0), std::max<int>(y0, ctx.scissor.y0), std::min<int>(ux1, ctx.scissor.x1),
                    std::min<int>(uy1, ctx.scissor.y1)};
        }
        const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4), ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
        const int n = std::max<int>(1, std::min<int>(batch.vertexCount, 3));
        for (int i = 0; i < n; ++i)
        {
            x0 = std::min(x0, batch.vertices[i].x - ofx);
            x1 = std::max(x1, batch.vertices[i].x - ofx);
            y0 = std::min(y0, batch.vertices[i].y - ofy);
            y1 = std::max(y1, batch.vertices[i].y - ofy);
        }
        HavenRect r{static_cast<int>(std::floor(x0)) - 1, static_cast<int>(std::floor(y0)) - 1, static_cast<int>(std::ceil(x1)) + 1,
                    static_cast<int>(std::ceil(y1)) + 1};
        r[0] = std::max<int>(r[0], ctx.scissor.x0);
        r[1] = std::max<int>(r[1], ctx.scissor.y0);
        r[2] = std::min<int>(r[2], ctx.scissor.x1);
        r[3] = std::min<int>(r[3], ctx.scissor.y1);
        return r;
    }

    // Texels a textured sprite or triangle can sample (after wrapping), or false when it can't be bounded.
    bool havenTexelRect(const GSPrimitiveBatch &batch, HavenRect &r)
    {
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;
        const int n = state.prim.type == GS_PRIM_SPRITE ? 2 : 3;
        float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;
        for (int i = 0; i < n; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            float u, t;
            if (state.prim.fst)
            {
                u = v.u / 16.0f;
                t = v.v / 16.0f;
            }
            else
            {
                if (!(v.q > 1.0e-8f))
                    return false;
                u = v.s / v.q * state.textureWidth;
                t = v.t / v.q * state.textureHeight;
            }
            if (!(std::fabs(u) < 1.0e6f && std::fabs(t) < 1.0e6f))
                return false;
            u0 = std::min(u0, u);
            u1 = std::max(u1, u);
            v0 = std::min(v0, t);
            v1 = std::max(v1, t);
        }
        if (state.prim.type == GS_PRIM_SPRITE)
        {
            // sprite texel coordinates stay between the two corners' (fst corners are whole texels); a nearest
            // sample truncates, a bilinear one reads floor(c - 0.5) and the texel after it
            if (state.prim.fst)
            {
                u0 = std::min(batch.vertices[0].u >> 4, batch.vertices[1].u >> 4);
                u1 = std::max(batch.vertices[0].u >> 4, batch.vertices[1].u >> 4);
                v0 = std::min(batch.vertices[0].v >> 4, batch.vertices[1].v >> 4);
                v1 = std::max(batch.vertices[0].v >> 4, batch.vertices[1].v >> 4);
            }
            r = {static_cast<int>(std::floor(u0)) - 1, static_cast<int>(std::floor(v0)) - 1, static_cast<int>(std::floor(u1)) + 1,
                 static_cast<int>(std::floor(v1)) + 1};
        }
        else
        {
            const float mu = 2.0f + (u1 - u0) * 0.01f, mv = 2.0f + (v1 - v0) * 0.01f;
            r = {static_cast<int>(std::floor(u0 - mu)), static_cast<int>(std::floor(v0 - mv)), static_cast<int>(std::ceil(u1 + mu)),
                 static_cast<int>(std::ceil(v1 + mv))};
        }
        auto wrap = [](int &lo, int &hi, int size, uint32_t mode, int rmin, int rmax) -> bool
        {
            switch (mode & 3u)
            {
            case 0: return lo >= 0 && hi <= size - 1;
            case 1: lo = std::clamp(lo, 0, size - 1); hi = std::clamp(hi, 0, size - 1); return true;
            case 2: lo = std::min(std::max(lo, rmin), rmax); hi = std::min(std::max(hi, rmin), rmax); return true;
            default: return false;
            }
        };
        const uint64_t clamp = ctx.clamp;
        return wrap(r[0], r[2], state.textureWidth, static_cast<uint32_t>(clamp & 3u), static_cast<int>((clamp >> 4) & 0x3FFu),
                    static_cast<int>((clamp >> 14) & 0x3FFu)) &&
               wrap(r[1], r[3], state.textureHeight, static_cast<uint32_t>((clamp >> 2) & 3u), static_cast<int>((clamp >> 24) & 0x3FFu),
                    static_cast<int>((clamp >> 34) & 0x3FFu));
    }
}

// Converts one primitive into GPU records (lines become points) and queues it, drawing what is queued first
// when the two could disagree about memory.
void GSCpuBackend::HavenGpuSubmit(const GSPrimitiveBatch &batch)
{
    HavenNativeGl::GlTimer glTimerCs_(m_havenGpu->nativeGl.tmGl[6]);
    HavenGsGpu &g = *m_havenGpu;
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    if (batch.vertexCount == 0u)
        return;
    if (ctx.scissor.x0 > ctx.scissor.x1 || ctx.scissor.y0 > ctx.scissor.y1)
        return;

    if (state.prim.tme && (isFourBitIndexedPsm(ctx.tex0.psm) || isEightBitIndexedPsm(ctx.tex0.psm)) && g.nativeGl.gpuClutDirty)
        g.syncClutToGpu(m_vram);

    HavenGpuState st;
    havenMakeState(state, st, g.clutSlot);

    // page sets, as PrepareTexturePageCache computes them
    const uint32_t maxX = ctx.scissor.x1, maxY = ctx.scissor.y1;
    const PageSpan frame = pageSpan(st.fbp, st.fbw, st.fpsm, 0u, 0u, maxX, maxY);
    const PageSpan depth = pageSpan(st.zbp, st.fbw, st.zpsm, 0u, 0u, maxX, maxY);
    const bool usesDepth = st.ztest >= 2u || !ctx.zbuf.zmask;
    // lines and points are never textured (as in DrawLine and the point path)
    const bool samples = state.prim.tme && (state.prim.type == GS_PRIM_SPRITE || state.prim.type == GS_PRIM_TRIANGLE ||
                                            state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN);
    PageSpan texture{};
    if (samples)
        texture = havenTexturePages(state);
    const HavenRect drawRect = havenDrawRect(batch);
    // A texture with the frame's own addressing (same base, width and layout) is compared by rectangles:
    // drawing into one part of a buffer while sampling another part is common and needs no ordering.
    HavenRect texRect{};
    const auto &tex0 = ctx.tex0;
    const bool rectRead = samples && tex0.tbp0 == st.fbp && tex0.tbw == st.fbw &&
                          HavenGsAddr::format(tex0.psm).layout == HavenGsAddr::format(st.fpsm).layout &&
                          HavenGsAddr::format(tex0.psm).valid && havenTexelRect(batch, texRect);
    const bool depthAlias = samples && usesDepth && spansOverlap(texture, depth);
    const bool selfAlias = samples && (rectRead ? (havenRectsMeet(texRect, drawRect) || depthAlias) : (spansOverlap(texture, frame) || depthAlias));
    // Sampling its own target by rectangle (no depth overlap): reads come from a snapshot taken before the batch,
    // so such primitives can share a batch and one snapshot as long as they don't read what queued ones write.
    const bool batchedAlias = selfAlias && rectRead && !depthAlias;
    const bool targetsOverlap = usesDepth && spansOverlap(frame, depth);
    if (selfAlias && std::getenv("HAVEN_ALIAS_TRACE"))
    {
        static int shown = 0;
        if (shown++ < 60)
            std::fprintf(stderr, "[alias] type %d fst %d tex tbp %u tbw %u psm %02x tw %u th %u clamp %llx | fb %u fbw %u psm %02x z %u zpsm %02x uses %d | rectRead %d tex [%d,%d..%d,%d] draw [%d,%d..%d,%d] depthAlias %d v0 (%.1f,%.1f u%u v%u) v1 (%.1f,%.1f u%u v%u)\n",
                         state.prim.type, state.prim.fst, tex0.tbp0, tex0.tbw, tex0.psm, state.textureWidth, state.textureHeight,
                         (unsigned long long)ctx.clamp, st.fbp, st.fbw, st.fpsm, st.zbp, st.zpsm, usesDepth, rectRead, texRect[0], texRect[1], texRect[2],
                         texRect[3], drawRect[0], drawRect[1], drawRect[2], drawRect[3], depthAlias, batch.vertices[0].x, batch.vertices[0].y,
                         batch.vertices[0].u, batch.vertices[0].v, batch.vertices[1].x, batch.vertices[1].y, batch.vertices[1].u, batch.vertices[1].v);
    }

    const uint64_t key = (static_cast<uint64_t>(st.fbp) << 40) ^ (static_cast<uint64_t>(st.fbw) << 32) ^ (static_cast<uint64_t>(st.fpsm) << 24) ^
                         (static_cast<uint64_t>(st.zbp) << 8) ^ st.zpsm ^ (usesDepth ? (1ull << 63) : 0ull);
    int flushFirst = 0;
    if (!g.prims.empty())
    {
        if (!g.haveTarget || g.targetKey != key)
            flushFirst = 1;
        else if (samples && (rectRead ? (havenAnyMeets(g.drawRects, texRect) || anyPage(g.drawDepthPages, texture)) : anyPage(g.drawWritePages, texture)))
            flushFirst = rectRead ? 2 : 3;
        else if (anyPage(g.pageReadPages, frame) || havenAnyMeets(g.readRects, drawRect))
            flushFirst = 4;
        else if (usesDepth && (anyPage(g.pageReadPages, depth) || (!g.readRects.empty() && spansOverlap(depth, frame))))
            flushFirst = 5;
        else if ((selfAlias && !batchedAlias) || targetsOverlap || g.prims.size() >= kHavenMaxBatch)
            flushFirst = selfAlias && !batchedAlias ? 6 : targetsOverlap ? 7 : 8;
    }
    if (flushFirst)
        g.flushDraws(m_vram, flushFirst);
    if (selfAlias)
    {
        g.flushWrites(m_vram);
        g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, texture.first, texture.count);
        const PageSpan need = batchedAlias ? pageSpan(tex0.tbp0, tex0.tbw, tex0.psm, static_cast<uint32_t>(std::max(texRect[0], 0)),
                                                      static_cast<uint32_t>(std::max(texRect[1], 0)), static_cast<uint32_t>(std::max(texRect[2], 0)),
                                                      static_cast<uint32_t>(std::max(texRect[3], 0)))
                                           : texture;
        const bool covered = g.snapValid && g.snapSpan.count != 0u && (g.snapSpan.count >= 512u ||
                             ((need.first + 512u - g.snapSpan.first) % 512u) + need.count <= g.snapSpan.count);
        if (!covered)
        {
            // copy the whole texture area: the next primitives of the effect usually read further along it
            g.snapshot(texture);
            g.snapValid = batchedAlias;
            g.snapSpan = texture;
        }
        st.flags |= kHavenF_SNAP;
        g.batchUsesSnap = true;
        ++g.statSnapshotPrims;
    }

    const uint32_t stateIndex = g.addState(st);
    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;
    const int sx0 = ctx.scissor.x0, sx1 = ctx.scissor.x1, sy0 = ctx.scissor.y0, sy1 = ctx.scissor.y1;
    size_t added = 0;
    auto pushPoint = [&](int x, int y, uint32_t rgba, uint32_t z, uint32_t fog)
    {
        if (x < sx0 || x > sx1 || y < sy0 || y > sy1)
            return;
        HavenGpuPrim p{};
        p.type = 0u;
        p.state = stateIndex;
        p.bx0 = p.bx1 = x;
        p.by0 = p.by1 = y;
        p.rgba0 = rgba;
        p.z0lo = z;
        p.fog0 = fog;
        g.prims.push_back(p);
        ++added;
    };

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
    {
        const float ofxF = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float ofyF = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        int x0 = static_cast<int>(std::ceil(v0.x - ofxF)), y0 = static_cast<int>(std::ceil(v0.y - ofyF));
        int x1 = static_cast<int>(std::ceil(v1.x - ofxF)), y1 = static_cast<int>(std::ceil(v1.y - ofyF));
        if (x0 > x1)
            std::swap(x0, x1);
        if (y0 > y1)
            std::swap(y0, y1);
        const int spanX = std::max(1, x1 - x0), spanY = std::max(1, y1 - y0);
        const int ux1 = x0 + spanX - 1, uy1 = y0 + spanY - 1;
        if (ux1 < sx0 || x0 > sx1 || uy1 < sy0 || y0 > sy1)
            break;
        HavenGpuPrim p{};
        p.type = 2u;
        p.state = stateIndex;
        p.bx0 = clampInt(x0, sx0, sx1);
        p.by0 = clampInt(y0, sy0, sy1);
        p.bx1 = clampInt(ux1, sx0, sx1);
        p.by1 = clampInt(uy1, sy0, sy1);
        p.fx0 = static_cast<float>(x0);
        p.fy0 = static_cast<float>(y0);
        p.fx1 = std::max(1.0f, static_cast<float>(spanX));
        p.fy1 = std::max(1.0f, static_cast<float>(spanY));
        p.rgba1 = havenPack(v1.r, v1.g, v1.b, v1.a);
        p.z1lo = static_cast<uint32_t>(v1.z);
        p.fog1 = v1.fog;
        if (state.prim.tme)
        {
            if (state.prim.fst)
            {
                p.s0 = static_cast<float>(v0.u >> 4);
                p.t0 = static_cast<float>(v0.v >> 4);
                p.s1 = static_cast<float>(v1.u >> 4);
                p.t1 = static_cast<float>(v1.v >> 4);
            }
            else
            {
                const float q0 = fabsQ(v0.q), q1 = fabsQ(v1.q);
                p.s0 = (v0.s / q0) * static_cast<float>(state.textureWidth);
                p.t0 = (v0.t / q0) * static_cast<float>(state.textureHeight);
                p.s1 = (v1.s / q1) * static_cast<float>(state.textureWidth);
                p.t1 = (v1.t / q1) * static_cast<float>(state.textureHeight);
            }
        }
        g.prims.push_back(p);
        ++added;
        break;
    }
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
    {
        const float fx0 = v0.x - static_cast<float>(ofx), fy0 = v0.y - static_cast<float>(ofy);
        const float fx1 = v1.x - static_cast<float>(ofx), fy1 = v1.y - static_cast<float>(ofy);
        const float fx2 = v2.x - static_cast<float>(ofx), fy2 = v2.y - static_cast<float>(ofy);
        int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
        int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
        int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
        int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));
        minX = clampInt(minX, sx0, sx1);
        maxX = clampInt(maxX, sx0, sx1);
        minY = clampInt(minY, sy0, sy1);
        maxY = clampInt(maxY, sy0, sy1);
        const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
        if (std::fabs(denom) < 0.001f)
            break;
        HavenGpuPrim p{};
        p.type = 3u;
        p.state = stateIndex;
        p.bx0 = minX;
        p.bx1 = maxX;
        p.by0 = minY;
        p.by1 = maxY;
        p.fx0 = fx0; p.fy0 = fy0; p.fx1 = fx1; p.fy1 = fy1; p.fx2 = fx2; p.fy2 = fy2;
        p.winding = denom < 0.0f ? -1.0f : 1.0f;
        p.invAbsDenom = 1.0f / std::fabs(denom);
        p.rgba0 = havenPack(v0.r, v0.g, v0.b, v0.a);
        p.rgba1 = havenPack(v1.r, v1.g, v1.b, v1.a);
        p.rgba2 = havenPack(v2.r, v2.g, v2.b, v2.a);
        p.s0 = v0.s; p.s1 = v1.s; p.s2 = v2.s;
        p.t0 = v0.t; p.t1 = v1.t; p.t2 = v2.t;
        p.q0 = v0.q; p.q1 = v1.q; p.q2 = v2.q;
        p.uv0 = v0.u | (static_cast<uint32_t>(v0.v) << 16);
        p.uv1 = v1.u | (static_cast<uint32_t>(v1.v) << 16);
        p.uv2 = v2.u | (static_cast<uint32_t>(v2.v) << 16);
        p.fog0 = v0.fog; p.fog1 = v1.fog; p.fog2 = v2.fog;
        uint32_t w[2];
        std::memcpy(w, &v0.z, 8); p.z0lo = w[0]; p.z0hi = w[1];
        std::memcpy(w, &v1.z, 8); p.z1lo = w[0]; p.z1hi = w[1];
        std::memcpy(w, &v2.z, 8); p.z2lo = w[0]; p.z2hi = w[1];
        g.prims.push_back(p);
        ++added;
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
    {
        // DrawLine, emitting each pixel it would write as a point
        int x0 = static_cast<int>(v0.x) - ofx, y0 = static_cast<int>(v0.y) - ofy;
        const int x1 = static_cast<int>(v1.x) - ofx, y1 = static_cast<int>(v1.y) - ofy;
        const int dx = std::abs(x1 - x0), dy = -std::abs(y1 - y0);
        const int sx = (x0 < x1) ? 1 : -1, sy = (y0 < y1) ? 1 : -1;
        int err = dx + dy;
        int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
        if (totalSteps == 0)
            totalSteps = 1;
        for (int step = 0;; ++step)
        {
            const float t = static_cast<float>(step) / static_cast<float>(totalSteps);
            uint8_t r, gg, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
                gg = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
                b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
                a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
            }
            else
            {
                r = v1.r; gg = v1.g; b = v1.b; a = v1.a;
            }
            const double z = (v0.z + (v1.z - v0.z) * t);
            const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
            pushPoint(x0, y0, havenPack(r, gg, b, a), static_cast<uint32_t>(z), fog);
            if (x0 == x1 && y0 == y1)
                break;
            const int e2 = 2 * err;
            if (e2 >= dy) { err += dy; x0 += sx; }
            if (e2 <= dx) { err += dx; y0 += sy; }
        }
        break;
    }
    case GS_PRIM_POINT:
        pushPoint(static_cast<int>(v0.x) - ofx, static_cast<int>(v0.y) - ofy, havenPack(v0.r, v0.g, v0.b, v0.a),
                  static_cast<uint32_t>(v0.z), v0.fog);
        break;
    default:
        break;
    }
    if (added == 0u)
    {
        if (g.prims.empty())
        {
            g.states.clear();
            g.stateIndex.clear();
        }
        return;
    }
    g.haveTarget = true;
    g.targetKey = key;
    markPages(g.drawWritePages, frame);
    markPages(g.drawFramePages, frame);
    havenAddRect(g.drawRects, drawRect);
    if (usesDepth)
    {
        markPages(g.drawWritePages, depth);
        markPages(g.drawDepthPages, depth);
    }
    if (samples)
    {
        markPages(g.drawReadPages, texture);
        {
            const uint32_t extentU = (ctx.clamp & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureWidth, 1u);
            const uint32_t extentV = ((ctx.clamp >> 2) & 0x2u) != 0u ? 1024u : std::max<uint32_t>(state.textureHeight, 1u);
            const uint64_t readKey = uint64_t(tex0.tbp0) | (uint64_t(tex0.tbw) << 14) | (uint64_t(tex0.psm) << 20) |
                                     (uint64_t(extentU) << 26) | (uint64_t(extentV) << 37);
            if (readKey != g.lastReadKey)
            {
                g.lastReadKey = readKey;
                havenEachBlock(tex0.tbp0, tex0.tbw, tex0.psm, 0u, 0u, extentU - 1u, extentV - 1u,
                               [&](uint32_t b) { g.drawReadBlocks.set(b & 16383u); return false; });
            }
        }
        if (rectRead)
            havenAddRect(g.readRects, texRect);
        else
            markPages(g.pageReadPages, texture);
    }
    if ((selfAlias && !batchedAlias) || targetsOverlap)
        g.flushDraws(m_vram, 23); // drawn alone
}

namespace
{
    bool havenPendingTouches(const HavenGsGpu &g, const PageSpan &span, bool writes)
    {
        return !g.prims.empty() && (anyPage(g.drawWritePages, span) || (writes && anyPage(g.drawReadPages, span)));
    }

    bool havenNativeGlAllOn()
    {
        static const bool on = []()
        {
            const char *v = std::getenv("PS2X_NATIVE_GL_ALL");
            return !(v && v[0] == '0');
        }();
        return on;
    }

    // Fallback helper: convert a native vertex into a GSVertex for compute/CPU GS.
    inline GSVertex havenToGsVert(const HavenNativeVertex &nv)
    {
        GSVertex v{};
        v.x = nv.x;
        v.y = nv.y;
        v.z = nv.z;
        v.s = nv.s;
        v.t = nv.t;
        v.q = nv.q;
        v.r = static_cast<uint8_t>(nv.rgba & 0xFFu);
        v.g = static_cast<uint8_t>((nv.rgba >> 8) & 0xFFu);
        v.b = static_cast<uint8_t>((nv.rgba >> 16) & 0xFFu);
        v.a = static_cast<uint8_t>((nv.rgba >> 24) & 0xFFu);
        v.u = nv.u;
        v.v = nv.v;
        v.fog = nv.fog;
        return v;
    }
}

namespace
{
    // haven-local: why a native strip cannot use the GL path (mirrors HavenNativeGl::buildKey order)
    inline int havenGlWhy(const GSDrawState &state, bool targetsOverlap)
    {
        const auto &ctx = state.context;
        if (targetsOverlap) return 2;
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24) return 3;
        if (ctx.zbuf.psm != GS_PSM_Z24 && ctx.zbuf.psm != GS_PSM_Z32) return 4;
        if (!HavenNativeGl::isByteAlignedFbmsk(ctx.frame.fbmsk)) return 5;
        if (state.pabe) return 6;
        if (ctx.scissor.x0 > ctx.scissor.x1 || ctx.scissor.y0 > ctx.scissor.y1 || ctx.scissor.x1 >= 1024u || ctx.scissor.y1 >= 1024u) return 7;
        if (state.prim.abe)
        {
            const uint32_t asel = static_cast<uint32_t>(ctx.alpha & 3u);
            const uint32_t bsel = static_cast<uint32_t>((ctx.alpha >> 2) & 3u);
            const uint32_t csel = static_cast<uint32_t>((ctx.alpha >> 4) & 3u);
            const uint32_t dsel = static_cast<uint32_t>((ctx.alpha >> 6) & 3u);
            const bool cOk = (csel == 0u || csel == 2u);
            const bool eqOk = (dsel == 1u) && ((asel == 0u && bsel == 1u) || (asel == 0u && bsel == 2u) || (asel == 2u && bsel == 0u));
            if (!cOk || !eqOk) return 10;
        }
        return 11;
    }

    // haven-local: PS2X_GL_WHY_TRACE=1 prints every distinct GS state that falls back to the compute GS
    // (first time seen) and every ~5 s the most frequent ones, so the remaining GL gaps can be targeted.
    inline void havenGlWhyTrace(const GSDrawState &state, int why, uint32_t count, bool selfAlias, bool depthAlias)
    {
        static const bool on = []() { const char *v = std::getenv("PS2X_GL_WHY_TRACE"); return v && v[0] != '0'; }();
        if (!on)
            return;
        static std::unordered_map<std::string, uint64_t> seen;
        static auto last = std::chrono::steady_clock::now();
        const auto &ctx = state.context;
        char sig[512];
        std::snprintf(sig, sizeof(sig),
                      "why=%d prim=%d iip=%d tme=%d fst=%d abe=%d fge=%d pabe=%d | fb fbp=%u fbw=%u psm=%02x fbmsk=%08x | z zbp=%u psm=%02x zmask=%d | "
                      "test=%05llx alpha=%llx fba=%d | tex tbp=%u tbw=%u psm=%02x tw=%u th=%u tfx=%u tcc=%u clamp=%llx lin=%d alias=%d/%d | sc=%u,%u-%u,%u",
                      why, int(state.prim.type), int(state.prim.iip), int(state.prim.tme), int(state.prim.fst), int(state.prim.abe), int(state.prim.fge), int(state.pabe),
                      ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm, ctx.frame.fbmsk, ctx.zbuf.zbp, ctx.zbuf.psm, int(ctx.zbuf.zmask),
                      (unsigned long long)(ctx.test & 0x7FFFFull), (unsigned long long)ctx.alpha, int(ctx.fba & 1ull),
                      state.prim.tme ? ctx.tex0.tbp0 : 0u, state.prim.tme ? ctx.tex0.tbw : 0u, state.prim.tme ? ctx.tex0.psm : 0u,
                      state.prim.tme ? ctx.tex0.tw : 0u, state.prim.tme ? ctx.tex0.th : 0u, state.prim.tme ? ctx.tex0.tfx : 0u,
                      state.prim.tme ? ctx.tex0.tcc : 0u, state.prim.tme ? (unsigned long long)ctx.clamp : 0ull,
                      int(state.prim.tme && state.linearFilter), int(selfAlias), int(depthAlias),
                      ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1, ctx.scissor.y1);
        auto it = seen.find(sig);
        if (it == seen.end())
        {
            if (seen.size() < 400)
            {
                seen.emplace(sig, count);
                std::fprintf(stderr, "[haven-glwhy] new: %s\n", sig);
            }
        }
        else
            it->second += count;
        const auto now = std::chrono::steady_clock::now();
        if (now - last > std::chrono::seconds(5))
        {
            last = now;
            std::vector<std::pair<uint64_t, const std::string *>> top;
            for (auto &kv : seen)
                top.emplace_back(kv.second, &kv.first);
            std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
            for (size_t i = 0; i < top.size() && i < 12; ++i)
                std::fprintf(stderr, "[haven-glwhy] top %zu: %llu verts | %s\n", i, (unsigned long long)top[i].first, top[i].second->c_str());
        }
    }

}

void GSCpuBackend::HavenGpuSubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count)
{
    HavenNativeGl::GlTimer glTimerSt_(m_havenGpu->nativeGl.tmGl[4]);
    HavenGsGpu &g = *m_havenGpu;
    const auto &ctx = state.context;
    const GSPrimType ptype = state.prim.type;
    const bool isSprite = (ptype == GS_PRIM_SPRITE);
    if (havenGfxSettings().hdrActive.load(std::memory_order_relaxed) != 0)
        g.hud.note(state); // HDR (patch 52)
    if (count < (isSprite ? 2u : 3u) || (ptype != GS_PRIM_TRIANGLE && ptype != GS_PRIM_TRISTRIP && ptype != GS_PRIM_TRIFAN && !isSprite))
        return;

    // haven-local (#20 stage 2): Haven's stencil-style shadow buffer natively at render scale.
    //   P1  CT32 sprites, no texture / blend, fbmsk 0, alpha 0      -> clear (drawn normally; arms the state)
    //   P2  CT32, fbmsk 0xCF000000, blend (Cs-0)*As+Cd, COLCLAMP 0   -> shadow volumes: green counts +1 / -1 (wraps),
    //       alpha bits 4-5 = As bits 4-5. Drawn as exact GL add / subtract (FIX 128) with alpha = As & 0x30 (the
    //       cleared alpha has no other bits), one batch per flat-shaded colour.
    //   M   ordinary CT32 draws in between (Haven's own model: green set low so he does not shadow himself) are drawn
    //       normally (palette indices below 128 are transparent, so their other alpha bits never show)
    //   P3  CT32 sprites, fbmsk 0x7F808080, colour 0, As < 128         -> alpha bit 7 := 0 (and R, G, B &= 0x80 when
    //       not blending), native compute
    //   P4  CT16 view of the same buffer, fbmsk 0x7FFFFFFF, x = u + 8 -> alpha bit 7 := green bit 7 (native compute)
    //   The composite then reads the buffer as T8H through the CLUT (HavenNativeGl RTT palette path).
    //   PS2X_NATIVE_SHADOW=0 turns it off (compute GS does all of it at 1x, as before).
    if (g.nativeGl.ready && g.nativeGl.enabled && g.nativeGl.vramFree && g.nativeGl.shadowA7Ok && !g.inShadowXform)
    {
        const uint32_t sFbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        const uint32_t sFbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        const bool sameShadow = (g.shadowPhase != 0 && g.shadowFbp == sFbp && g.shadowFbw == sFbw);
        const uint32_t alphaReg = static_cast<uint32_t>(ctx.alpha & 0xFFu);
        const bool ate = (ctx.test & 1ull) != 0ull;
        const uint32_t afail = static_cast<uint32_t>((ctx.test >> 12) & 3ull);
        const bool zte = ((ctx.test >> 16) & 1ull) != 0ull;
        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17) & 3ull);
        // Colour-carrying vertices: a sprite takes the colour of its second vertex (the first can hold anything).
        const uint32_t colFirst = isSprite ? 1u : 0u, colStep = isSprite ? 2u : 1u;
        bool flat = true;
        for (uint32_t i = colFirst + colStep; i < count; i += colStep)
            if (verts[i].rgba != verts[colFirst].rgba) { flat = false; break; }
        const uint32_t col0 = verts[colFirst].rgba;
        const uint32_t a0 = col0 >> 24;

        if (isSprite && ctx.frame.psm == GS_PSM_CT32 && !state.prim.tme && !state.prim.abe && ctx.frame.fbmsk == 0u && flat && a0 == 0u)
        {
            g.shadowFbp = sFbp;
            g.shadowFbw = sFbw;
            g.shadowPhase = 1;
            // fall through: the clear itself is an ordinary native draw
        }
        else if (sameShadow && g.shadowPhase == 1 && ctx.frame.psm == GS_PSM_CT32 &&
                 (ctx.frame.fbmsk & 0x00FFFFFFu) == 0u && (ctx.frame.fbmsk & 0x80000000u) != 0u &&
                 state.prim.abe && alphaReg == 0x48u && !state.prim.tme && !state.prim.fge && !state.pabe && ctx.zbuf.zmask &&
                 (!ate || afail == 1u) && (ptype != GS_PRIM_SPRITE))
        {
            // Split into flat-shaded triangles (colour of the last vertex, iip = 0) grouped by colour.
            static thread_local std::vector<HavenNativeVertex> tri;
            static thread_local std::vector<uint32_t> triCol;
            tri.clear();
            triCol.clear();
            auto addTri = [&](const HavenNativeVertex &va, const HavenNativeVertex &vb, const HavenNativeVertex &vc)
            {
                const uint32_t col = state.prim.iip ? 0xFFFFFFFFu : vc.rgba;
                tri.push_back(va); tri.push_back(vb); tri.push_back(vc);
                triCol.push_back(col);
            };
            if (ptype == GS_PRIM_TRIANGLE)
            {
                for (uint32_t i = 0; i + 2u < count; i += 3u)
                    if (!verts[i + 2u].adc) addTri(verts[i], verts[i + 1u], verts[i + 2u]);
            }
            else if (ptype == GS_PRIM_TRISTRIP)
            {
                for (uint32_t i = 2u; i < count; ++i)
                    if (!verts[i].adc) addTri(verts[i - 2u], verts[i - 1u], verts[i]);
            }
            else // TRIFAN
            {
                for (uint32_t i = 2u; i < count; ++i)
                    if (!verts[i].adc) addTri(verts[0], verts[i - 1u], verts[i]);
            }
            bool ok = !tri.empty();
            for (uint32_t c : triCol)
                if (c == 0xFFFFFFFFu) { ok = false; break; } // gouraud: not this pattern
            if (ok)
            {
                std::vector<uint32_t> done;
                for (size_t t = 0; t < triCol.size(); ++t)
                {
                    const uint32_t col = triCol[t];
                    if (std::find(done.begin(), done.end(), col) != done.end())
                        continue;
                    done.push_back(col);
                    const uint32_t cg = (col >> 8) & 0xFFu, ca = col >> 24;
                    const uint32_t vG = (cg * ca) >> 7;                  // GS: (Cs - 0) * As >> 7
                    const bool sub = (state.colclamp == 0u) && vG >= 128u; // wraps: + vG == - (256 - vG)
                    const uint32_t c = sub ? (256u - vG) : std::min<uint32_t>(vG, 255u);
                    const uint32_t aMask = (~ctx.frame.fbmsk >> 24) & 0xFFu;
                    GSDrawState st = state;
                    st.prim.type = GS_PRIM_TRIANGLE;
                    st.prim.iip = false;
                    st.context.frame.fbmsk = (aMask == 0u) ? 0xFF000000u : 0u;
                    st.context.alpha = (sub ? (2ull | (0ull << 2) | (2ull << 4) | (1ull << 6))   // (0 - Cs) * FIX + Cd
                                            : (0ull | (2ull << 2) | (2ull << 4) | (1ull << 6)))  // (Cs - 0) * FIX + Cd
                                       | (128ull << 32);
                    st.context.test &= ~1ull; // alpha test off: FB_ONLY + ZMSK gives the same result
                    static thread_local std::vector<HavenNativeVertex> grp;
                    grp.clear();
                    const uint32_t rgba = c | (c << 8) | (c << 16) | ((ca & aMask) << 24);
                    for (size_t u = t; u < triCol.size(); ++u)
                    {
                        if (triCol[u] != col)
                            continue;
                        for (int k = 0; k < 3; ++k)
                        {
                            HavenNativeVertex v = tri[u * 3u + k];
                            v.rgba = rgba;
                            v.adc = 0u;
                            grp.push_back(v);
                        }
                    }
                    g.inShadowXform = true;
                    HavenGpuSubmitNativeStrip(st, grp.data(), static_cast<uint32_t>(grp.size()));
                    g.inShadowXform = false;
                }
                ++g.statShadowVol;
                return;
            }
        }
        else if (sameShadow && g.shadowPhase == 1 && isSprite && ctx.frame.psm == GS_PSM_CT32 && ctx.frame.fbmsk == 0x7F808080u &&
                 (!state.prim.abe || alphaReg == 0x48u) && !state.prim.tme && !state.prim.fge && flat && (col0 & 0x00FFFFFFu) == 0u &&
                 a0 < 128u && (!ate || afail == 1u) &&
                 (!zte || ztst == 1u || (ztst == 2u && verts[colFirst].z >= (ctx.zbuf.psm == GS_PSM_Z24 ? 16777215.0 : 4294967295.0))))
        {
            // Sprite colour 0: with blending (Cs - 0) * As + Cd = Cd, without it the low 7 bits of R, G, B become 0.
            const float fofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f, fofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
            bool ok = true;
            if (!g.dirty.empty())
                g.flushWrites(m_vram);
            if (!g.prims.empty())
                g.flushDraws(m_vram, 22);
            for (uint32_t i = 0; i + 1u < count && ok; i += 2u)
            {
                if (verts[i + 1u].adc)
                    continue;
                int x0 = static_cast<int>(std::ceil(verts[i].x - fofx)), y0 = static_cast<int>(std::ceil(verts[i].y - fofy));
                int x1 = static_cast<int>(std::ceil(verts[i + 1u].x - fofx)), y1 = static_cast<int>(std::ceil(verts[i + 1u].y - fofy));
                if (x0 > x1) std::swap(x0, x1);
                if (y0 > y1) std::swap(y0, y1);
                x0 = std::max(x0, static_cast<int>(ctx.scissor.x0)); y0 = std::max(y0, static_cast<int>(ctx.scissor.y0));
                x1 = std::min(x1, static_cast<int>(ctx.scissor.x1) + 1); y1 = std::min(y1, static_cast<int>(ctx.scissor.y1) + 1);
                if (x1 <= x0 || y1 <= y0)
                    continue;
                ok = g.nativeGl.shadowClearAlpha7(g.gl, sFbp, sFbw, static_cast<uint32_t>(x0), static_cast<uint32_t>(y0),
                                                  static_cast<uint32_t>(x1), static_cast<uint32_t>(y1), !state.prim.abe);
            }
            if (ok)
            {
                ++g.statShadowSkip;
                return;
            }
            g.shadowPhase = 0; // fall back to the compute GS for this one and everything after it
        }
        else if (sameShadow && isSprite && ctx.frame.psm == GS_PSM_CT16 && ctx.frame.fbmsk == 0x7FFFFFFFu && state.prim.tme &&
                 ctx.tex0.psm == GS_PSM_CT16 && ctx.tex0.tbp0 == sFbp && std::max<uint32_t>(ctx.tex0.tbw, 1u) == sFbw &&
                 !state.prim.abe && !state.prim.fge && ctx.zbuf.zmask && (!zte || ztst == 1u) && !ate &&
                 (ctx.tex0.tfx == 0u || ctx.tex0.tfx == 1u))
        {
            // GS sprite coverage: pixels ceil(x0) .. ceil(x1) - 1 (the game uses x = 16k + 7.5 .. 16k + 15.5).
            const float fofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f, fofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
            const float texW = static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.tw, 10u));
            const float texH = static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.th, 10u));
            struct Strip { uint32_t x0, y0, x1, y1, va; };
            static thread_local std::vector<Strip> strips;
            strips.clear();
            bool ok = true;
            for (uint32_t i = 0; i + 1u < count && ok; i += 2u)
            {
                if (verts[i + 1u].adc)
                    continue;
                const HavenNativeVertex &v0 = verts[i], &v1 = verts[i + 1u];
                const int ix0 = static_cast<int>(std::ceil(v0.x - fofx)), iy0 = static_cast<int>(std::ceil(v0.y - fofy));
                const int ix1 = static_cast<int>(std::ceil(v1.x - fofx)), iy1 = static_cast<int>(std::ceil(v1.y - fofy));
                float u0, u1, w0, w1;
                if (state.prim.fst)
                {
                    u0 = static_cast<float>(v0.u >> 4); u1 = static_cast<float>(v1.u >> 4);
                    w0 = static_cast<float>(v0.v >> 4); w1 = static_cast<float>(v1.v >> 4);
                }
                else
                {
                    const float q0 = std::fabs(v0.q) > 1.0e-8f ? v0.q : 1.0f, q1 = std::fabs(v1.q) > 1.0e-8f ? v1.q : 1.0f;
                    u0 = v0.s / q0 * texW; u1 = v1.s / q1 * texW;
                    w0 = v0.t / q0 * texH; w1 = v1.t / q1 * texH;
                }
                const int iu0 = static_cast<int>(std::lround(u0)), iu1 = static_cast<int>(std::lround(u1));
                const int iv0 = static_cast<int>(std::lround(w0)), iv1 = static_cast<int>(std::lround(w1));
                if (ix0 < 0 || iy0 < 0 || ix1 - ix0 != 8 || (ix0 & 15) != 8 || iu0 != ix0 - 8 || iu1 != ix1 - 8 ||
                    iv0 != iy0 || iv1 != iy1 || iy1 <= iy0)
                {
                    ok = false;
                    break;
                }
                strips.push_back({static_cast<uint32_t>(ix0), static_cast<uint32_t>(iy0),
                                  static_cast<uint32_t>(ix1), static_cast<uint32_t>(iy1), v1.rgba >> 24});
            }
            if (ok && !strips.empty())
            {
                if (!g.dirty.empty())
                    g.flushWrites(m_vram);
                if (!g.prims.empty())
                    g.flushDraws(m_vram, 22);
                bool first = true, all = true;
                for (const Strip &sp : strips)
                {
                    const bool r = g.nativeGl.shadowCopyGreenToAlpha(g.gl, sFbp, sFbw, sp.x0, sp.y0, sp.x1, sp.y1,
                                                                    state.texa.ta0, state.texa.ta1, state.texa.aem ? 1u : 0u,
                                                                    ctx.tex0.tfx, sp.va);
                    if (!r && first) { all = false; break; }
                    first = false;
                }
                if (all)
                {
                    g.shadowPhase = 2;
                    return;
                }
            }
        }
        else if (sameShadow && g.shadowPhase == 1 && ctx.frame.psm == GS_PSM_CT32 && ctx.frame.fbmsk == 0u)
        {
            // M: drawn normally; the pattern continues. (Its pixels get a low green, so alpha bit 7 stays 0 after
            // pass 4 and the CLUT (indices 0-127 = transparent) ignores their other alpha bits.)
        }
        else if (g.shadowPhase != 0 && sFbp == g.shadowFbp)
        {
            g.shadowPhase = 0; // anything else drawn into the shadow buffer ends the pattern
        }
    }
    // haven-local: integer UV (FST) -> normalized STQ so the GL path can draw it (texel = u / 16 either way)
    if (state.prim.tme && state.prim.fst && g.nativeGl.ready && g.nativeGl.enabled)
    {
        static thread_local std::vector<HavenNativeVertex> fstVerts;
        fstVerts.assign(verts, verts + count);
        const float invW = 1.0f / static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.tw, 10u));
        const float invH = 1.0f / static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.th, 10u));
        for (auto &v : fstVerts)
        {
            v.s = (isSprite ? static_cast<float>(v.u >> 4) : (static_cast<float>(v.u) * (1.0f / 16.0f))) * invW;
            v.t = (isSprite ? static_cast<float>(v.v >> 4) : (static_cast<float>(v.v) * (1.0f / 16.0f))) * invH;
            v.q = 1.0f;
        }
        GSDrawState stq = state;
        stq.prim.fst = false;
        HavenGpuSubmitNativeStrip(stq, fstVerts.data(), count);
        return;
    }

    auto fallbackCompute = [&]()
    {
        HavenNativeGl::GlTimer glTimerFb_(g.nativeGl.tmGl[5]);
        g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
        ++g.nativeGl.statFallbacks;
        GSPrimitiveBatch batch{};
        batch.state = state;
        batch.vertexCount = 3u;
        if (isSprite) // haven-local: native point sprites (2 vertices, kick on the second)
        {
            batch.vertexCount = 2u;
            for (uint32_t i = 0; i + 1u < count; i += 2u)
            {
                if (verts[i + 1u].adc)
                    continue;
                batch.vertices[0] = havenToGsVert(verts[i + 0u]);
                batch.vertices[1] = havenToGsVert(verts[i + 1u]);
                HavenGpuSubmit(batch);
            }
        }
        else if (ptype == GS_PRIM_TRIANGLE)
        {
            for (uint32_t i = 0; i + 2u < count; i += 3u)
            {
                if (verts[i + 2u].adc)
                    continue;
                batch.vertices[0] = havenToGsVert(verts[i + 0u]);
                batch.vertices[1] = havenToGsVert(verts[i + 1u]);
                batch.vertices[2] = havenToGsVert(verts[i + 2u]);
                HavenGpuSubmit(batch);
            }
        }
        else if (ptype == GS_PRIM_TRISTRIP)
        {
            for (uint32_t i = 2u; i < count; ++i)
            {
                if (verts[i].adc)
                    continue;
                batch.vertices[0] = havenToGsVert(verts[i - 2u]);
                batch.vertices[1] = havenToGsVert(verts[i - 1u]);
                batch.vertices[2] = havenToGsVert(verts[i]);
                HavenGpuSubmit(batch);
            }
        }
        else // GS_PRIM_TRIFAN
        {
            batch.vertices[0] = havenToGsVert(verts[0]);
            for (uint32_t i = 2u; i < count; ++i)
            {
                if (verts[i].adc)
                    continue;
                batch.vertices[1] = havenToGsVert(verts[i - 1u]);
                batch.vertices[2] = havenToGsVert(verts[i]);
                HavenGpuSubmit(batch);
            }
        }
    };

    if (!g.nativeGl.ready || !g.nativeGl.enabled)
    {
        ++g.nativeGl.statWhy[0];
        fallbackCompute();
        return;
    }

    const uint32_t fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
    const uint32_t fpsm = ctx.frame.psm;
    const uint32_t zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const uint32_t zpsm = ctx.zbuf.psm;
    const uint32_t maxX = ctx.scissor.x1, maxY = ctx.scissor.y1;
    const PageSpan frame = pageSpan(fbp, fbw, fpsm, 0u, 0u, maxX, maxY);
    const PageSpan depth = pageSpan(zbp, fbw, zpsm, 0u, 0u, maxX, maxY);
    const bool usesDepth = (((ctx.test >> 17) & 3ull) >= 2ull) || !ctx.zbuf.zmask;
    const bool targetsOverlap = usesDepth && spansOverlap(frame, depth);
    PageSpan texture{};
    bool selfAlias = false, depthAlias = false;
    if (state.prim.tme)
    {
        texture = havenTexturePages(state);
        selfAlias = spansOverlap(texture, frame);
        // haven-local (Bug 3 perf): PS2 power-of-two texture height (e.g. 1024x256 on fbp=275) spills 10 pages into
        // the adjacent target (fbp=345). In vramFree mode, if tex0 resolves to a DISTINCT live ColorSurface (tbp0 != fbp),
        // drawing to fbp cannot modify that ColorSurface, so it is NOT a self-alias (avoids ~800 flushVerts/frame!).
        if (selfAlias && g.nativeGl.vramFree && ctx.tex0.tbp0 != fbp)
        {
            const uint32_t checkPsm = (ctx.tex0.psm == 0x1Bu) ? 0x00u : ctx.tex0.psm;
            if (g.nativeGl.findValidColorSurface(ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u), checkPsm,
                                                 state.textureWidth, state.textureHeight) != nullptr)
                selfAlias = false;
        }
        depthAlias = usesDepth && spansOverlap(texture, depth);
    }

    // haven-local (#20 / Bug 3 / new_rec_2): Native scaled Z-to-Z copy sprite(s) (e.g. fbp=275 <- zbp=140,
    // Z24->Z32 workspace copy on fbp=275, and CT32<-CT24 reading Z24 depth data on fbp=275 when DepthSurface is live).
    const bool isZ24ReadAsCt24 = (fpsm == GS_PSM_CT32 && ctx.tex0.psm == GS_PSM_CT24 && g.nativeGl.lightMaskOk &&
                                  ctx.frame.fbmsk == 0u && (!state.prim.abe || (ctx.alpha & 0xFFu) == 0u) &&
                                  g.nativeGl.findValidDepthSurface(ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u), GS_PSM_Z24) != nullptr);
    if (g.nativeGl.vramFree && isSprite && count >= 2u && state.prim.tme && ctx.frame.fbmsk == 0u &&
        ((!state.prim.abe && (fpsm == GS_PSM_Z24 || fpsm == GS_PSM_Z32) && (ctx.tex0.psm == GS_PSM_Z24 || ctx.tex0.psm == GS_PSM_Z32)) ||
         isZ24ReadAsCt24))
    {
        if (!g.dirty.empty())
            g.flushWrites(m_vram);
        if (!g.prims.empty())
            g.flushDraws(m_vram, 22);
        const uint32_t reqW = fbw * 64u;
        const uint32_t reqH = std::min<uint32_t>(1024u, std::max<uint32_t>(224u, maxY + 1u));
        const PageSpan dstSpan = pageSpan(fbp, fbw, isZ24ReadAsCt24 ? GS_PSM_CT32 : fpsm, 0u, 0u, reqW - 1u, reqH - 1u);
        const float fofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float fofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        const float texW = static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.tw, 10u));
        const float texH = static_cast<float>(1u << std::min<uint32_t>(ctx.tex0.th, 10u));
        bool allOk = true;
        const bool z24ToZ32 = (fpsm == GS_PSM_Z32 && ctx.tex0.psm == GS_PSM_Z24 && g.nativeGl.lightMaskOk);
        bool hasPendingLz = false;
        int lzIx0 = 0, lzIy0 = 0, lzIx1 = 0, lzIy1 = 0;
        float lzSx0 = 0.0f, lzSy0 = 0.0f, lzSx1 = 0.0f, lzSy1 = 0.0f;
        uint32_t lzAlpha = 0u;
        auto flushPendingLz = [&]()
        {
            if (!hasPendingLz)
                return;
            hasPendingLz = false;
            allOk = g.nativeGl.lightMaskCopyZ(g.gl, g.bufVram, g.bufSnap, g.bufTables,
                                              ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u), GS_PSM_Z24,
                                              fbp, fbw, reqW, reqH, dstSpan.first, dstSpan.count,
                                              lzSx0, lzSy0, lzSx1, lzSy1,
                                              static_cast<uint32_t>(lzIx0), static_cast<uint32_t>(lzIy0),
                                              static_cast<uint32_t>(lzIx1), static_cast<uint32_t>(lzIy1),
                                              lzAlpha, z24ToZ32, isZ24ReadAsCt24);
        };
        for (uint32_t i = 0; i + 1u < count && allOk; i += 2u)
        {
            if (verts[i + 1u].adc)
                continue;
            const HavenNativeVertex &v0 = verts[i], &v1 = verts[i + 1u];
            float dx0 = v0.x - fofx, dy0 = v0.y - fofy, dx1 = v1.x - fofx, dy1 = v1.y - fofy;
            float sx0, sy0, sx1, sy1;
            if (state.prim.fst)
            {
                sx0 = static_cast<float>(v0.u) / 16.0f; sy0 = static_cast<float>(v0.v) / 16.0f;
                sx1 = static_cast<float>(v1.u) / 16.0f; sy1 = static_cast<float>(v1.v) / 16.0f;
            }
            else
            {
                const float q0 = std::fabs(v0.q) > 1.0e-8f ? v0.q : 1.0f;
                const float q1 = std::fabs(v1.q) > 1.0e-8f ? v1.q : 1.0f;
                sx0 = (v0.s / q0) * texW; sy0 = (v0.t / q0) * texH;
                sx1 = (v1.s / q1) * texW; sy1 = (v1.t / q1) * texH;
            }
            if (dx0 > dx1) { std::swap(dx0, dx1); std::swap(sx0, sx1); }
            if (dy0 > dy1) { std::swap(dy0, dy1); std::swap(sy0, sy1); }
            if (z24ToZ32 || isZ24ReadAsCt24)
            {
                int ix0 = std::max(static_cast<int>(std::ceil(dx0)), static_cast<int>(ctx.scissor.x0));
                int iy0 = std::max(static_cast<int>(std::ceil(dy0)), static_cast<int>(ctx.scissor.y0));
                int ix1 = std::min(static_cast<int>(std::ceil(dx1)), static_cast<int>(ctx.scissor.x1) + 1);
                int iy1 = std::min(static_cast<int>(std::ceil(dy1)), static_cast<int>(ctx.scissor.y1) + 1);
                if (ix1 <= ix0 || iy1 <= iy0)
                    continue;
                const uint32_t alphaByte = (ctx.tex0.tcc == 0u) ? (v1.rgba >> 24) : 0u;
                // Coalesce horizontally adjacent PS2 column strips into one rect so we dispatch once per light.
                const float newSlope = (sx1 - sx0) / static_cast<float>(ix1 - ix0);
                const float curSlope = hasPendingLz ? (lzSx1 - lzSx0) / static_cast<float>(lzIx1 - lzIx0) : 0.0f;
                if (hasPendingLz && iy0 == lzIy0 && iy1 == lzIy1 && alphaByte == lzAlpha &&
                    ix0 == lzIx1 && std::fabs(sy0 - lzSy0) < 0.02f && std::fabs(sy1 - lzSy1) < 0.02f &&
                    std::fabs(sx0 - lzSx1) < 0.02f && std::fabs(newSlope - curSlope) < 0.01f)
                {
                    lzIx1 = ix1;
                    lzSx1 = sx1;
                }
                else
                {
                    flushPendingLz();
                    if (!allOk)
                        break;
                    hasPendingLz = true;
                    lzIx0 = ix0; lzIy0 = iy0; lzIx1 = ix1; lzIy1 = iy1;
                    lzSx0 = sx0; lzSy0 = sy0; lzSx1 = sx1; lzSy1 = sy1;
                    lzAlpha = alphaByte;
                }
            }
            else if (ctx.tex0.psm == fpsm)
            {
                allOk = g.nativeGl.copyDepthSurfaceDirect(g.gl, g.bufVram, g.bufSnap, g.bufTables,
                                                          ctx.tex0.tbp0, std::max<uint32_t>(ctx.tex0.tbw, 1u), fpsm,
                                                          fbp, fbw, fpsm, reqW, reqH, dstSpan.first, dstSpan.count,
                                                          sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1);
            }
            else
            {
                allOk = false;
            }
        }
        if (allOk)
            flushPendingLz();
        if (allOk)
        {
            ++g.nativeGl.statStrips;
            return;
        }
    }

    // haven-local (Bug 3): Native scaled single-bit / masked Z-tested sprite passes on shared fbp == zbp (e.g. fbp=275 cave light-mask).
    if (g.nativeGl.vramFree && g.nativeGl.lightMaskOk && isSprite && count >= 2u && !state.prim.tme && !state.prim.fge &&
        ctx.zbuf.zmask && fbp == zbp &&
        (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_Z24 || fpsm == GS_PSM_Z32) &&
        (zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z32) &&
        (!state.prim.abe || (ctx.frame.fbmsk & 0x00FFFFFFu) == 0x00FFFFFFu))
    {
        const bool ate = (ctx.test & 1ull) != 0ull;
        const uint32_t atst = static_cast<uint32_t>((ctx.test >> 1) & 7ull);
        const uint32_t aref = static_cast<uint32_t>((ctx.test >> 4) & 0xFFull);
        const uint32_t afail = static_cast<uint32_t>((ctx.test >> 12) & 3ull);
        const bool date = ((ctx.test >> 14) & 1ull) != 0ull;
        const bool zte = ((ctx.test >> 16) & 1ull) != 0ull;
        const uint32_t ztst = zte ? static_cast<uint32_t>((ctx.test >> 17) & 3ull) : 1u;
        if (!date && (!ate || afail == 0u || afail == 1u || afail == 2u))
        {
            if (!g.dirty.empty())
                g.flushWrites(m_vram);
            if (!g.prims.empty())
                g.flushDraws(m_vram, 22);
            const float fofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
            const float fofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
            const uint32_t effFbmsk = ctx.frame.fbmsk | ((fpsm == GS_PSM_Z24 || fpsm == GS_PSM_CT24) ? 0xFF000000u : 0u);
            const bool fbIsZ = (fpsm == GS_PSM_Z24 || fpsm == GS_PSM_Z32);
            const bool zIsZ = (zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z32);
            const bool zIs24 = (zpsm == GS_PSM_Z24);
            bool allOk = true;
            bool hasPendingLm = false;
            int lmIx0 = 0, lmIy0 = 0, lmIx1 = 0, lmIy1 = 0;
            uint32_t lmRgba = 0u, lmSpZ = 0u;
            auto flushPendingLm = [&]()
            {
                if (!hasPendingLm)
                    return;
                hasPendingLm = false;
                allOk = g.nativeGl.lightMaskBit(g.gl, fbp, fbw,
                                                static_cast<uint32_t>(lmIx0), static_cast<uint32_t>(lmIy0),
                                                static_cast<uint32_t>(lmIx1), static_cast<uint32_t>(lmIy1),
                                                lmRgba, effFbmsk, lmSpZ, fbIsZ, zIsZ, zIs24, ztst);
            };
            for (uint32_t i = 0; i + 1u < count && allOk; i += 2u)
            {
                if (verts[i + 1u].adc)
                    continue;
                const HavenNativeVertex &v0 = verts[i], &v1 = verts[i + 1u];
                uint32_t rgba = v1.rgba;
                if (ctx.fba & 1ull)
                    rgba |= 0x80000000u;
                if (ate)
                {
                    const uint32_t a = v1.rgba >> 24;
                    bool pass = true;
                    switch (atst)
                    {
                    case 0: pass = false; break;
                    case 1: pass = true; break;
                    case 2: pass = (a < aref); break;
                    case 3: pass = (a <= aref); break;
                    case 4: pass = (a == aref); break;
                    case 5: pass = (a >= aref); break;
                    case 6: pass = (a > aref); break;
                    case 7: pass = (a != aref); break;
                    }
                    if (!pass && (afail == 0u || afail == 2u))
                        continue; // KEEP or ZB_ONLY with zmask=1 -> no FB write
                }
                int ix0 = static_cast<int>(std::ceil(std::min(v0.x, v1.x) - fofx));
                int iy0 = static_cast<int>(std::ceil(std::min(v0.y, v1.y) - fofy));
                int ix1 = static_cast<int>(std::ceil(std::max(v0.x, v1.x) - fofx));
                int iy1 = static_cast<int>(std::ceil(std::max(v0.y, v1.y) - fofy));
                ix0 = std::max(ix0, static_cast<int>(ctx.scissor.x0));
                iy0 = std::max(iy0, static_cast<int>(ctx.scissor.y0));
                ix1 = std::min(ix1, static_cast<int>(ctx.scissor.x1) + 1);
                iy1 = std::min(iy1, static_cast<int>(ctx.scissor.y1) + 1);
                if (ix1 <= ix0 || iy1 <= iy0)
                    continue;
                const uint32_t spZ = (v1.z >= 0.0) ? static_cast<uint32_t>(v1.z) : static_cast<uint32_t>(static_cast<int32_t>(v1.z));
                // Coalesce horizontally adjacent PS2 column strips so all 16 bit-plane passes share one rect & batch into 1 dispatch!
                if (hasPendingLm && rgba == lmRgba && spZ == lmSpZ && iy0 == lmIy0 && iy1 == lmIy1 &&
                    (ix0 == lmIx1 || ix1 == lmIx0))
                {
                    lmIx0 = std::min(lmIx0, ix0);
                    lmIx1 = std::max(lmIx1, ix1);
                }
                else
                {
                    flushPendingLm();
                    if (!allOk)
                        break;
                    hasPendingLm = true;
                    lmIx0 = ix0; lmIy0 = iy0; lmIx1 = ix1; lmIy1 = iy1;
                    lmRgba = rgba; lmSpZ = spZ;
                }
            }
            if (allOk)
                flushPendingLm();
            if (allOk)
            {
                ++g.nativeGl.statStrips;
                return;
            }
        }
    }

    HavenNativeGlNS::GlStateKey key{};
    if (targetsOverlap || !HavenNativeGl::buildKey(state, key, selfAlias, depthAlias, g.nativeGl.vramFree))
    {
        ++g.nativeGl.statWhy[havenGlWhy(state, targetsOverlap)];
        havenGlWhyTrace(state, havenGlWhy(state, targetsOverlap), count, selfAlias, depthAlias);
        fallbackCompute();
        return;
    }

    // haven-local: the GL pass loads / stores a (fbw * 64) x H rectangle of the target. A draw that reaches
    // x >= fbw * 64 wraps into other rows of the buffer on the GS (the same GS addresses as pixels further
    // down), so it cannot be drawn into that rectangle: let the compute GS draw it.
    const uint32_t bufW = fbw * 64u;
    if (maxX >= bufW)
    {
        float vxMax = -1.0e30f;
        for (uint32_t i = 0; i < count; ++i)
            vxMax = std::max(vxMax, verts[i].x);
        const float ofxWrap = static_cast<float>(ctx.xyoffset.ofx >> 4);
        if (vxMax - ofxWrap >= static_cast<float>(bufW))
        {
            ++g.nativeGl.statWhy[12];
            havenGlWhyTrace(state, 12, count, selfAlias, depthAlias);
            fallbackCompute();
            return;
        }
    }

    // Ensure any pending compute-GS writes or draws land in bufVram first.
    // In VRAM-free mode, skip flushing deferred texture uploads here — they only materialize if progLoad/progDecodeTex needs bufVram!
    if (!g.nativeGl.vramFree || !g.dirty.empty())
        g.flushWrites(m_vram);
    if (!g.prims.empty())
        g.flushDraws(m_vram, 22);

    // haven-local: never wider than the buffer (fbw * 64). A scissor wider than a narrow render target (the
    // game keeps its 640-wide scissor for 128-wide shadow targets) used to make the pass 640 wide: columns
    // past fbw * 64 are the same GS addresses as rows further down, so the store pass wrote both the drawn
    // pixel and its stale copy, and which one won depended on GPU scheduling (striped shadow under Haven).
    const uint32_t reqW = bufW;
    const uint32_t reqH = std::min<uint32_t>(1024u, std::max<uint32_t>(g.nativeGl.passActive && g.nativeGl.curFbp == fbp && g.nativeGl.curFbw == fbw ? g.nativeGl.curH : 0u, maxY + 1u));
    const bool usesDepthNow = (key.ztest != 1u || key.zmask == 0u);
    const bool depthOk = (!usesDepthNow && g.nativeGl.vramFree) ||
                         (g.nativeGl.curDepthLoaded && g.nativeGl.curZbp == zbp && g.nativeGl.curZpsm == zpsm);
    const bool sameTarget = g.nativeGl.passActive &&
                            g.nativeGl.curFbp == fbp && g.nativeGl.curFbw == fbw &&
                            (g.nativeGl.vramFree || g.nativeGl.curFpsm == fpsm) &&
                            depthOk &&
                            g.nativeGl.curW >= reqW && g.nativeGl.curH >= reqH;
    if (!sameTarget)
    {
        g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
        // The pass stores the whole reqW x reqH rectangle back, so overlap checks and cache invalidation must
        // cover all of it, not only the first draw's scissor.
        const PageSpan passFrame = pageSpan(fbp, fbw, GS_PSM_CT32, 0u, 0u, reqW - 1u, reqH - 1u);
        const PageSpan passDepth = pageSpan(zbp, fbw, zpsm, 0u, 0u, reqW - 1u, reqH - 1u);
        g.nativeGl.beginPass(g.gl, g.bufVram, g.bufSnap, g.bufTables,
                             fbp, fbw, fpsm, zbp, zpsm, reqW, reqH,
                             passFrame.first, passFrame.count, passDepth.first, passDepth.count,
                             [&](uint32_t, uint32_t) { g.flushWrites(m_vram); }, usesDepthNow);
    }

    float uvScaleX = 1.0f, uvScaleY = 1.0f;
    bool usedUvRect = false;
    if (state.prim.tme)
    {
        bool isScaledRtt = false;
        uint32_t needUvRect[4] = {};
        const uint32_t *needUvPtr = nullptr;
        bool allowDirectRtt = false;
        if (g.nativeGl.vramFree && (ctx.tex0.psm == 0x1Bu || (!selfAlias && ctx.tex0.psm == GS_PSM_CT32)))
        {
            float uMin = 1.0e30f, vMin = 1.0e30f, uMax = -1.0e30f, vMax = -1.0e30f;
            bool uvOk = (count > 0u);
            for (uint32_t i = 0; i < count; ++i)
            {
                const float q = verts[i].q;
                if (std::fabs(q) <= 1.0e-6f) { uvOk = false; break; }
                const float u = verts[i].s / q;
                const float v = verts[i].t / q;
                if (!std::isfinite(u) || !std::isfinite(v)) { uvOk = false; break; }
                uMin = std::min(uMin, u); vMin = std::min(vMin, v);
                uMax = std::max(uMax, u); vMax = std::max(vMax, v);
            }
            if (uvOk && uMin >= -0.001f && vMin >= -0.001f && uMax <= 1.001f && vMax <= 1.001f)
            {
                const uint32_t outW = HavenNativeGl::scaleDim(state.textureWidth, g.nativeGl.curResScaleX);
                const uint32_t outH = HavenNativeGl::scaleDim(state.textureHeight, g.nativeGl.curResScale);
                const float padX = std::max(2.0f, 2.0f * g.nativeGl.curResScaleX);
                const float padY = std::max(2.0f, 2.0f * g.nativeGl.curResScale);
                needUvRect[0] = static_cast<uint32_t>(std::max(0.0f, std::floor(uMin * outW - padX)));
                needUvRect[1] = static_cast<uint32_t>(std::max(0.0f, std::floor(vMin * outH - padY)));
                needUvRect[2] = std::min(outW, static_cast<uint32_t>(std::ceil(uMax * outW + padX)));
                needUvRect[3] = std::min(outH, static_cast<uint32_t>(std::ceil(vMax * outH + padY)));
                if (ctx.tex0.psm == 0x1Bu && needUvRect[2] > needUvRect[0] && needUvRect[3] > needUvRect[1])
                    needUvPtr = needUvRect;
                if (!selfAlias && ctx.tex0.psm == GS_PSM_CT32 && key.wrapU <= 2u && key.wrapV <= 2u)
                {
                    allowDirectRtt = true;
                    needUvPtr = needUvRect;
                }
            }
        }
        usedUvRect = (needUvPtr != nullptr);
        key.texId = g.nativeGl.getOrDecodeTexture(g.gl, g.bufVram, g.bufSnap, g.bufTables, g.bufClut,
                                                  state, g.clutSlot, texture.first, texture.count,
                                                  [&](uint32_t, uint32_t, bool idx) {
                                                      g.flushWrites(m_vram);
                                                      if (idx) g.syncClutToGpu(m_vram);
                                                  },
                                                  &isScaledRtt, needUvPtr, allowDirectRtt, &uvScaleX, &uvScaleY);
        if (isScaledRtt && (key.wrapU >= 2u || key.wrapV >= 2u) &&
            (g.nativeGl.curResScale > 1.001f || g.nativeGl.curResScaleX > 1.001f))
        {
            const float sc = g.nativeGl.curResScale;
            const float scU = g.nativeGl.curResScaleX; // Item #15: horizontal scale may differ
            if (key.wrapU == 2u)
            {
                key.clampMinU = static_cast<uint16_t>(HavenNativeGl::scaleDim(key.clampMinU, scU));
                key.clampMaxU = static_cast<uint16_t>(std::max<uint32_t>(key.clampMinU, HavenNativeGl::scaleDim(key.clampMaxU + 1u, scU) - 1u));
            }
            if (key.wrapV == 2u)
            {
                key.clampMinV = static_cast<uint16_t>(HavenNativeGl::scaleDim(key.clampMinV, sc));
                key.clampMaxV = static_cast<uint16_t>(std::max<uint32_t>(key.clampMinV, HavenNativeGl::scaleDim(key.clampMaxV + 1u, sc) - 1u));
            }
        }
        // Smooth low-res 1x compute-GS shadow mask (fbp=345) when composited onto a scaled high-res framebuffer
        if (!isScaledRtt && (g.nativeGl.curResScale > 1.001f || g.nativeGl.curResScaleX > 1.001f) && key.linear == 0u && key.wrapU <= 1u && key.wrapV <= 1u &&
            ctx.tex0.tbp0 >= 345u * 32u && ctx.tex0.tbp0 < 415u * 32u)
        {
            key.linear = 1u;
        }
    }

    const float ofx = static_cast<float>(ctx.xyoffset.ofx >> 4);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy >> 4);
    const double zInv = (zpsm == GS_PSM_Z24) ? (1.0 / 16777216.0) : (1.0 / 4294967296.0);
    const bool iip = state.prim.iip;
    const uint32_t firstVert = static_cast<uint32_t>(g.nativeGl.verts.size());
    uint32_t addedTris = 0u;

    auto pushTri = [&](const HavenNativeVertex &a, const HavenNativeVertex &b, const HavenNativeVertex &c)
    {
        const float fx0 = a.x - ofx, fy0 = a.y - ofy;
        const float fx1 = b.x - ofx, fy1 = b.y - ofy;
        const float fx2 = c.x - ofx, fy2 = c.y - ofy;
        const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
        if (std::fabs(denom) < 0.001f)
            return;
        const uint32_t c0 = iip ? a.rgba : c.rgba;
        const uint32_t c1 = iip ? b.rgba : c.rgba;
        const uint32_t c2 = c.rgba;
        g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx0, fy0, static_cast<float>(a.z * zInv), a.s * uvScaleX, a.t * uvScaleY, a.q, c0, a.fog});
        g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx1, fy1, static_cast<float>(b.z * zInv), b.s * uvScaleX, b.t * uvScaleY, b.q, c1, b.fog});
        g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx2, fy2, static_cast<float>(c.z * zInv), c.s * uvScaleX, c.t * uvScaleY, c.q, c2, c.fog});
        ++addedTris;
    };

    if (isSprite)
    {
        // haven-local (Bug 2 / #20): Real PS2 GS sprite coverage: pixels [ceil(x0), ceil(x1)) x [ceil(y0), ceil(y1)).
        // Truncating with static_cast<int> loses the right/bottom pixel of sprites with fractional coords (e.g.
        // -0.25..173.75), leaving stale alpha=0x80 pixels in fbp=345 that show up as orange grid lines in dark caves
        // and black vertical lines on the TT logo screen.
        const float fofxS = ofx, fofyS = ofy;
        for (uint32_t i = 0; i + 1u < count; i += 2u)
        {
            if (verts[i + 1u].adc)
                continue;
            const HavenNativeVertex &v0 = verts[i], &v1 = verts[i + 1u];
            const float q0 = std::fabs(v0.q) > 1.0e-8f ? v0.q : 1.0f;
            const float q1 = std::fabs(v1.q) > 1.0e-8f ? v1.q : 1.0f;
            float s0 = v0.s / q0, t0 = v0.t / q0;
            float s1 = v1.s / q1, t1 = v1.t / q1;
            int ix0 = static_cast<int>(std::floor(v0.x - fofxS + 0.5f));
            int iy0 = static_cast<int>(std::floor(v0.y - fofyS + 0.5f));
            int ix1 = static_cast<int>(std::floor(v1.x - fofxS + 0.5f));
            int iy1 = static_cast<int>(std::floor(v1.y - fofyS + 0.5f));
            if (ix0 > ix1) { std::swap(ix0, ix1); std::swap(s0, s1); }
            if (iy0 > iy1) { std::swap(iy0, iy1); std::swap(t0, t1); }
            if (ix1 <= ix0 || iy1 <= iy0)
                continue;
            const float x0 = static_cast<float>(ix0) + ofx, y0 = static_cast<float>(iy0) + ofy;
            const float x1 = static_cast<float>(ix1) + ofx, y1 = static_cast<float>(iy1) + ofy;
            HavenNativeVertex a = v1, b = v1, c = v1, d = v1;
            a.x = x0; a.y = y0; a.s = s0; a.t = t0; a.q = 1.0f;
            b.x = x1; b.y = y0; b.s = s1; b.t = t0; b.q = 1.0f;
            c.x = x0; c.y = y1; c.s = s0; c.t = t1; c.q = 1.0f;
            d.x = x1; d.y = y1; d.s = s1; d.t = t1; d.q = 1.0f;
            pushTri(a, b, c);
            pushTri(b, d, c);
        }
    }
    else if (ptype == GS_PRIM_TRIANGLE)
    {
        for (uint32_t i = 0; i + 2u < count; i += 3u)
            if (!verts[i + 2u].adc)
                pushTri(verts[i], verts[i + 1u], verts[i + 2u]);
    }
    else if (ptype == GS_PRIM_TRISTRIP)
    {
        for (uint32_t i = 2u; i < count; ++i)
            if (!verts[i].adc)
                pushTri(verts[i - 2u], verts[i - 1u], verts[i]);
    }
    else // GS_PRIM_TRIFAN
    {
        for (uint32_t i = 2u; i < count; ++i)
            if (!verts[i].adc)
                pushTri(verts[0], verts[i - 1u], verts[i]);
    }

    if (addedTris == 0u)
        return;

    const uint32_t addedVerts = addedTris * 3u;
    if (!g.nativeGl.cmds.empty() && g.nativeGl.cmds.back().key == key &&
        g.nativeGl.cmds.back().first + g.nativeGl.cmds.back().count == firstVert)
    {
        g.nativeGl.cmds.back().count += addedVerts;
    }
    else
    {
        g.nativeGl.cmds.push_back(HavenNativeGlNS::GlDrawCmd{key, firstVert, addedVerts});
    }
    if (selfAlias && g.nativeGl.vramFree && g.nativeGl.activeColor)
    {
        g.nativeGl.flushVerts(g.gl);
        ++g.nativeGl.activeColor->surfaceGen;
    }
    ++g.nativeGl.statStrips;
    g.nativeGl.statTris += addedTris;

    if (g.nativeGl.verts.size() >= 65536u)
        g.nativeGl.flushVerts(g.gl);
    else if (!selfAlias && maxX < bufW && !usedUvRect && g.nativeGl.passActive && !g.nativeGl.cmds.empty())
    {
        g.lastTriFastOfx = ofx;
        g.lastTriFastOfy = ofy;
        g.lastTriFastZInv = zInv;
        g.lastTriFastUvScaleX = uvScaleX;
        g.lastTriFastUvScaleY = uvScaleY;
        g.lastTriFastIip = iip;
        g.lastTriFastCanCache = true;
    }
}

bool GSCpuBackend::HavenGpuExecute(Command &command)
{
    if (!m_havenGpu)
    {
        if (command.kind == Command::Kind::HavenReadback)
            return true;
        if (!m_havenMakeCurrent || m_havenGpuFailed)
            return false;
        HavenGpuStart();
        if (!m_havenGpu)
            return false;
    }
    HavenGsGpu &g = *m_havenGpu;
    if (m_havenNeedUpload.exchange(false))
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_vram && m_vram == g.uploadedFrom)
        {
            // GS reset (or new palette state): memory keeps its contents, and the GPU copy is the current
            // one (m_vram is not kept up to date), so only the palette starts over.
            g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
            g.flushDraws(m_vram, 24);
            g.resetClut(m_clut.data());
            g.nativeGl.lastClutCacheable = false;
            return HavenGpuExecute(command);
        }
        g.prims.clear();
        g.states.clear();
        g.stateIndex.clear();
        g.drawReadPages.reset();
        g.drawReadBlocks.reset();
        g.lastReadKey = ~0ull;
        g.drawWritePages.reset();
        g.drawFramePages.reset();
        g.drawDepthPages.reset();
        g.pageReadPages.reset();
        g.drawRects.clear();
        g.readRects.clear();
        g.haveTarget = false;
        if (m_vram)
            g.upload(m_vram);
        g.resetClut(m_clut.data());
    }
    if (!m_vram)
        return command.kind != Command::Kind::UploadImage && command.kind != Command::Kind::WriteVram;

    if (command.kind == Command::Kind::Submit && command.batch.state.havenHud &&
        havenGfxSettings().hdrActive.load(std::memory_order_relaxed) != 0)
        g.hud.mark(command.batch); // HDR (patch 52)

    // haven-local: ultra-fast path for consecutive Submit(1) 3-vertex GL triangles with identical GSDrawState
    // (e.g. terrain tile groups in levdesrl: skips buildKey, pageSpan, texture cache lookup, and per-strip timers)
    if (command.kind == Command::Kind::Submit && g.lastTriFastValid && command.batch.vertexCount == 3u)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (g.nativeGl.passActive && !g.nativeGl.cmds.empty() && g.nativeGl.verts.size() + 3u < 65536u &&
            std::memcmp(&command.batch.state, &g.lastTriState, sizeof(GSDrawState)) == 0)
        {
            const GSVertex &a = command.batch.vertices[0];
            const GSVertex &b = command.batch.vertices[1];
            const GSVertex &c = command.batch.vertices[2];
            const float fx0 = a.x - g.lastTriFastOfx, fy0 = a.y - g.lastTriFastOfy;
            const float fx1 = b.x - g.lastTriFastOfx, fy1 = b.y - g.lastTriFastOfy;
            const float fx2 = c.x - g.lastTriFastOfx, fy2 = c.y - g.lastTriFastOfy;
            const float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
            if (std::fabs(denom) >= 0.001f)
            {
                const uint32_t c2 = havenPack(c.r, c.g, c.b, c.a);
                const uint32_t c0 = g.lastTriFastIip ? havenPack(a.r, a.g, a.b, a.a) : c2;
                const uint32_t c1 = g.lastTriFastIip ? havenPack(b.r, b.g, b.b, b.a) : c2;
                const double zInv = g.lastTriFastZInv;
                const float uvX = g.lastTriFastUvScaleX, uvY = g.lastTriFastUvScaleY;
                g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx0, fy0, static_cast<float>(a.z * zInv), a.s * uvX, a.t * uvY, a.q, c0, a.fog});
                g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx1, fy1, static_cast<float>(b.z * zInv), b.s * uvX, b.t * uvY, b.q, c1, b.fog});
                g.nativeGl.verts.push_back(HavenNativeGlNS::GlVert{fx2, fy2, static_cast<float>(c.z * zInv), c.s * uvX, c.t * uvY, c.q, c2, c.fog});
                g.nativeGl.cmds.back().count += 3u;
                ++g.nativeGl.statStrips;
                ++g.nativeGl.statTris;
            }
            return true;
        }
    }
    g.lastTriFastValid = false;

    int timeSlot = HavenGsGpu::kTSubmit;
    switch (command.kind)
    {
    case Command::Kind::LoadClut: timeSlot = HavenGsGpu::kTClut; break;
    case Command::Kind::BeginTransfer: timeSlot = HavenGsGpu::kTTransfer; break;
    case Command::Kind::UploadImage: timeSlot = HavenGsGpu::kTUpload; break;
    case Command::Kind::ClearFramebuffer: timeSlot = HavenGsGpu::kTClear; break;
    case Command::Kind::WriteVram: timeSlot = HavenGsGpu::kTWrite; break;
    case Command::Kind::CaptureFrame: case Command::Kind::HavenReadback: timeSlot = HavenGsGpu::kTCapture; break;
    default: break;
    }
    HavenGsGpu::Timer commandTimer(g.tms[timeSlot]);
    switch (command.kind)
    {
    case Command::Kind::Submit:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const GSPrimType pt = command.batch.state.prim.type;
        const bool isGlTri = command.batch.vertexCount == 3u &&
                             (pt == GS_PRIM_TRIANGLE || pt == GS_PRIM_TRISTRIP || pt == GS_PRIM_TRIFAN);
        const bool isGlSprite = command.batch.vertexCount == 2u && pt == GS_PRIM_SPRITE;
        const bool isGlLine = command.batch.vertexCount == 2u && (pt == GS_PRIM_LINE || pt == GS_PRIM_LINESTRIP);
        const bool isGlPoint = command.batch.vertexCount == 1u && pt == GS_PRIM_POINT;
        if (havenNativeGlAllOn() && g.nativeGl.ready && g.nativeGl.enabled && (isGlTri || isGlSprite || isGlLine || isGlPoint))
        {
            auto packVert = [](const GSVertex &v) -> HavenNativeVertex {
                HavenNativeVertex o{};
                o.x = v.x; o.y = v.y; o.z = v.z;
                o.s = v.s; o.t = v.t; o.q = v.q;
                o.rgba = havenPack(v.r, v.g, v.b, v.a);
                o.u = v.u; o.v = v.v; o.fog = v.fog; o.adc = 0u; o.pad = 0u;
                return o;
            };
            GSDrawState st = command.batch.state;
            if (isGlTri || isGlSprite)
            {
                const uint32_t vc = isGlSprite ? 2u : 3u;
                HavenNativeVertex nv[3];
                for (uint32_t i = 0; i < vc; ++i)
                    nv[i] = packVert(command.batch.vertices[i]);
                st.prim.type = isGlSprite ? GS_PRIM_SPRITE : GS_PRIM_TRIANGLE;
                g.lastTriFastCanCache = false;
                HavenGpuSubmitNativeStrip(st, nv, vc);
                if (isGlTri && g.lastTriFastCanCache)
                {
                    g.lastTriState = command.batch.state;
                    g.lastTriFastValid = true;
                }
                return true;
            }
            if (isGlPoint)
            {
                HavenNativeVertex nv[2];
                nv[0] = packVert(command.batch.vertices[0]);
                nv[1] = nv[0];
                nv[1].x += 1.0f;
                nv[1].y += 1.0f;
                st.prim.type = GS_PRIM_SPRITE;
                st.prim.tme = false;
                HavenGpuSubmitNativeStrip(st, nv, 2u);
                return true;
            }
            // GS_PRIM_LINE / GS_PRIM_LINESTRIP: expand into a 1-PS2-pixel-wide quad (2 triangles)
            // so lines on fbp=0/70 stay in HavenNativeGl and never materialize/downgrade the scaled framebuffer!
            HavenNativeVertex v0 = packVert(command.batch.vertices[0]);
            HavenNativeVertex v1 = packVert(command.batch.vertices[1]);
            const float dx = v1.x - v0.x;
            const float dy = v1.y - v0.y;
            const float len = std::sqrt(dx * dx + dy * dy);
            const float nx = (len > 1e-4f) ? (-dy / len) * 0.5f : 0.0f;
            const float ny = (len > 1e-4f) ? ( dx / len) * 0.5f : 0.5f;
            HavenNativeVertex a = v0, b = v0, c = v1, d = v1;
            a.x -= nx; a.y -= ny;
            b.x += nx; b.y += ny;
            c.x -= nx; c.y -= ny;
            d.x += nx; d.y += ny;
            HavenNativeVertex tris[6] = {a, b, c, b, d, c};
            st.prim.type = GS_PRIM_TRIANGLE;
            st.prim.tme = false;
            HavenGpuSubmitNativeStrip(st, tris, 6u);
            return true;
        }
        g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
        HavenGpuSubmit(command.batch);
        return true;
    }
    case Command::Kind::HavenNativeStrip:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint32_t count = static_cast<uint32_t>(command.data.size() / sizeof(HavenNativeVertex));
        if (count >= 2u)
            HavenGpuSubmitNativeStrip(command.batch.state,
                                      reinterpret_cast<const HavenNativeVertex *>(command.data.data()), count);
        return true;
    }
    case Command::Kind::LoadClut:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const GSTex0Reg &tex0 = command.tex0;
        const GSTexClutReg &texclut = command.texclut;
        if (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm))
            return true;
        switch (tex0.cld)
        {
        case 1u: break;
        case 2u: m_clutCbp[0] = tex0.cbp; break;
        case 3u: m_clutCbp[1] = tex0.cbp; break;
        case 4u:
            if (m_clutCbp[0] == tex0.cbp)
                return true;
            m_clutCbp[0] = tex0.cbp;
            break;
        case 5u:
            if (m_clutCbp[1] == tex0.cbp)
                return true;
            m_clutCbp[1] = tex0.cbp;
            break;
        default:
            return true;
        }
        const bool sixteen = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
        const bool thirtyTwo = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
        if (!sixteen && !thirtyTwo)
            return true;
        const uint32_t sourceWidth = tex0.csm == 0u ? 1u : std::max<uint32_t>(texclut.cbw, 1u);
        const uint32_t maxX = tex0.csm == 0u ? 15u : (static_cast<uint32_t>(texclut.cou) << 4u) + 255u;
        const uint32_t maxY = tex0.csm == 0u ? 15u : texclut.cov;
        const PageSpan clutSpan = pageSpan(tex0.cbp, sourceWidth, tex0.cpsm, 0u, 0u, maxX, maxY);
        const bool fourBit = isFourBitIndexedPsm(tex0.psm);
        // haven-local (#6): Fast PC-side CLUT load directly from pcUploads (zero bufVram / progClut / CopyBufferSubData!).
        if (g.nativeGl.vramFree && g.dirty.empty() && !havenPendingTouches(g, clutSpan, false) &&
            !g.nativeGl.hasDirtySurfaceOnPages(clutSpan.first, clutSpan.count) &&
            g.nativeGl.tryLoadClutFromPc(tex0.cbp, tex0.cpsm, tex0.csm, tex0.csa, fourBit, clutSpan.first, clutSpan.count))
        {
            g.nativeGl.onClutLoaded(tex0.cbp, tex0.cpsm, tex0.csm, tex0.csa, fourBit,
                                    sourceWidth, maxX, maxY, clutSpan.first, clutSpan.count);
            ++g.statClut;
            return true;
        }
        g.syncClutToGpu(m_vram);
        g.flushWrites(m_vram);
        g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, clutSpan.first, clutSpan.count);
        if (havenPendingTouches(g, clutSpan, false))
            g.flushDraws(m_vram, 25);
        uint32_t next = g.clutSlot + 1u;
        if (next >= kHavenClutSlots)
        {
            g.flushDraws(m_vram, 26);
            g.gl.BindBuffer(HGL_COPY_READ_BUFFER, g.bufClut);
            g.gl.BindBuffer(HGL_COPY_WRITE_BUFFER, g.bufClut);
            g.gl.CopyBufferSubData(HGL_COPY_READ_BUFFER, HGL_COPY_WRITE_BUFFER, g.clutSlot * 2048u, 0, 2048);
            g.barrier();
            g.clutSlot = 0u;
            next = 1u;
        }
        g.qBegin(HavenGsGpu::kGClut);
        g.gl.BindBuffer(HGL_COPY_READ_BUFFER, g.bufClut);
        g.gl.BindBuffer(HGL_COPY_WRITE_BUFFER, g.bufClut);
        g.gl.CopyBufferSubData(HGL_COPY_READ_BUFFER, HGL_COPY_WRITE_BUFFER, g.clutSlot * 2048u, next * 2048u, 2048);
        g.barrier();
        g.gl.UseProgram(g.progClut);
        g.bindCommon();
        g.gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 3, g.bufClut);
        g.gl.Uniform4ui(g.uClutA, tex0.cpsm, tex0.cbp, tex0.csm, tex0.csa);
        g.gl.Uniform4ui(g.uClutB, fourBit ? 1u : 0u, texclut.cbw, texclut.cou, texclut.cov);
        g.gl.Uniform1ui(g.uClutSlot, next);
        g.gl.DispatchCompute(4, 1, 1);
        g.barrier();
        g.qEnd();
        g.gpuWait(HavenGsGpu::kTGpuOther);
        g.clutSlot = next;
        g.nativeGl.pcClutValid = false;
        g.nativeGl.gpuClutDirty = false;
        g.nativeGl.onClutLoaded(tex0.cbp, tex0.cpsm, tex0.csm, tex0.csa, fourBit,
                                sourceWidth, maxX, maxY, clutSpan.first, clutSpan.count);
        ++g.statClut;
        return true;
    }
    case Command::Kind::BeginTransfer:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const GSTransferCommand &tc = command.transfer;
        m_transfer = tc;
        m_transferState.x = tc.trxpos.dsax;
        m_transferState.y = tc.trxpos.dsay;
        m_transferState.totalPixels = static_cast<uint32_t>(tc.trxreg.rrw) * static_cast<uint32_t>(tc.trxreg.rrh);
        m_transferState.copiedPixels = 0u;
        m_transferState.direction = tc.direction;
        m_transferState.localToHostPendingBytes = 0u;
        m_uploadCarryBytes = 0u;
        const uint32_t rrw = tc.trxreg.rrw, rrh = tc.trxreg.rrh;
        const auto &bb = tc.bitbltbuf;
        g.pcXferActive = false;
        if (tc.direction == 0u && rrw && rrh)
        {
            if (havenCpuUpload())
            {
                const PageSpan dst = pageSpan(bb.dbp, std::max<uint32_t>(bb.dbw, 1u), bb.dpsm, tc.trxpos.dsax, tc.trxpos.dsay,
                                              tc.trxpos.dsax + rrw - 1u, tc.trxpos.dsay + rrh - 1u);
                g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, dst.first, dst.count);
                g.nativeGl.invalidatePages(dst.first, dst.count);
                if (havenPendingTouches(g, dst, true))
                    g.flushDraws(m_vram, 27);
            }
            else if (g.nativeGl.vramFree && tc.trxpos.dsax == 0u && tc.trxpos.dsay == 0u &&
                     (bb.dpsm == GS_PSM_CT32 || bb.dpsm == GS_PSM_CT24 || bb.dpsm == GS_PSM_CT16 ||
                      bb.dpsm == GS_PSM_CT16S || bb.dpsm == GS_PSM_T8 || bb.dpsm == GS_PSM_T4))
            {
                g.pcXferActive = true;
                g.pcXferDbp = bb.dbp;
                g.pcXferDbw = std::max<uint32_t>(bb.dbw, 1u);
                g.pcXferPsm = bb.dpsm;
                g.pcXferW = rrw;
                g.pcXferH = rrh;
                const PageSpan xferSp = pageSpan(bb.dbp, g.pcXferDbw, bb.dpsm, 0u, 0u, rrw - 1u, rrh - 1u);
                g.pcXferFirst = xferSp.first;
                g.pcXferCount = xferSp.count;
                g.pcXferBuf.clear();
            }
        }
        else if (tc.direction == 2u)
        {
            if (rrw * rrh == 0u)
            {
                m_transferState.direction = 3u;
                return true;
            }
            g.flushWrites(m_vram);
            const PageSpan src = pageSpan(bb.sbp, std::max<uint32_t>(bb.sbw, 1u), bb.spsm, tc.trxpos.ssax, tc.trxpos.ssay,
                                          tc.trxpos.ssax + rrw - 1u, tc.trxpos.ssay + rrh - 1u);
            const PageSpan dst = pageSpan(bb.dbp, std::max<uint32_t>(bb.dbw, 1u), bb.dpsm, tc.trxpos.dsax, tc.trxpos.dsay,
                                          tc.trxpos.dsax + rrw - 1u, tc.trxpos.dsay + rrh - 1u);
            // haven-local (#20): Native scaled ColorSurface-to-ColorSurface LocalToLocal fast path (avoids 1x bufVram downgrade!)
            if (g.nativeGl.vramFree && g.dirty.empty() && !spansOverlap(src, dst) &&
                !havenPendingTouches(g, src, false) && !havenPendingTouches(g, dst, true) &&
                g.nativeGl.copyColorSurfaceRectDirect(g.gl, g.bufVram, g.bufSnap, g.bufTables,
                                                      bb.sbp, std::max<uint32_t>(bb.sbw, 1u), bb.spsm, tc.trxpos.ssax, tc.trxpos.ssay,
                                                      bb.dbp, std::max<uint32_t>(bb.dbw, 1u), bb.dpsm, tc.trxpos.dsax, tc.trxpos.dsay,
                                                      rrw, rrh, dst.first, dst.count))
            {
                m_transferState.copiedPixels = rrw * rrh;
                m_transferState.direction = 3u;
                return true;
            }
            g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, src.first, src.count);
            g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, dst.first, dst.count);
            if (spansOverlap(src, dst))
            {
                // Overlapping copies depend on the pixel order (later reads see earlier writes): run the CPU
                // copy on an up-to-date m_vram; its writes go back as pending writes.
                g.flushDraws(m_vram, 28);
                g.readback(m_vram);
                PerformLocalToLocalTransfer();
                g.nativeGl.invalidatePages(dst.first, dst.count);
                return true;
            }
            if (havenPendingTouches(g, src, false) || havenPendingTouches(g, dst, true) || g.batchUsesSnap)
                g.flushDraws(m_vram, 29); // queued primitives may still read the snapshot this copy reuses
            g.snapshot(src);
            g.snapValid = false;
            g.gl.UseProgram(g.progL2L);
            g.bindCommon();
            g.gl.Uniform4ui(g.uL2LS, bb.spsm, bb.sbp, std::max<uint32_t>(bb.sbw, 1u), tc.trxpos.ssax);
            g.gl.Uniform4ui(g.uL2LD, bb.dpsm, bb.dbp, std::max<uint32_t>(bb.dbw, 1u), tc.trxpos.dsax);
            g.gl.Uniform4ui(g.uL2LR, rrw, rrh, tc.trxpos.dir, tc.trxpos.ssay | (static_cast<uint32_t>(tc.trxpos.dsay) << 16));
            g.qBegin(HavenGsGpu::kGL2L);
            g.gl.DispatchCompute((rrw * rrh + 63u) / 64u, 1, 1);
            g.barrier();
            g.qEnd();
            g.gpuWait(HavenGsGpu::kTGpuOther);
            g.nativeGl.invalidatePages(dst.first, dst.count);
            g.nativeGl.bumpPages(dst.first, dst.count);
            m_transferState.copiedPixels = rrw * rrh;
            m_transferState.direction = 3u;
        }
        else if (tc.direction == 1u)
        {
            g.flushWrites(m_vram);
            g.nativeGl.materializeAll(g.gl, g.bufVram, g.bufSnap, g.bufTables);
            g.flushDraws(m_vram, 30);
            g.readback(m_vram);
            PerformLocalToHostTransfer();
        }
        return true;
    }
    case Command::Kind::UploadImage:
    {
        if (havenCpuUpload())
        {
            // the CPU code writes m_vram through the recording write functions
            UploadImageNow(command.data.data(), static_cast<uint32_t>(command.data.size()));
            return true;
        }
        // Same pixel order and transfer bookkeeping as UploadImageNow, but the pixels go straight to the GPU
        // copy (m_vram is not kept current on the GPU path anyway).
        std::lock_guard<std::mutex> lock(m_mutex);
        const uint8_t *data = command.data.data();
        const uint32_t sizeBytes = static_cast<uint32_t>(command.data.size());
        if (!data || sizeBytes == 0u || m_transferState.direction != 0u)
            return true;
        if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
            return true;
        const uint32_t dbp = m_transfer.bitbltbuf.dbp;
        const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
        const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
        const uint32_t rrw = m_transfer.trxreg.rrw;
        const uint32_t dsax = m_transfer.trxpos.dsax, dsay = m_transfer.trxpos.dsay;
        uint32_t bytesPerPixel = 0u, inBits = 0u;
        switch (dpsm)
        {
        case GS_PSM_CT32: case GS_PSM_Z32: bytesPerPixel = 4u; break;
        case GS_PSM_CT24: case GS_PSM_Z24: bytesPerPixel = 3u; break;
        case GS_PSM_CT16: case GS_PSM_CT16S: case GS_PSM_Z16: case GS_PSM_Z16S: bytesPerPixel = 2u; break;
        case GS_PSM_T8: case GS_PSM_T8H: inBits = 8u; break;
        case GS_PSM_T4: case GS_PSM_T4HL: case GS_PSM_T4HH: inBits = 4u; break;
        default: return true; // nothing is written for other modes
        }
        const uint32_t first = m_transferState.copiedPixels;
        const uint32_t remaining = m_transferState.totalPixels - first;
        uint32_t pixels = 0u;
        const uint8_t *src = data;
        if (bytesPerPixel != 0u)
        {
            inBits = bytesPerPixel * 8u;
            uint32_t offset = 0u;
            static thread_local std::vector<uint8_t> stage;
            stage.clear();
            if (m_uploadCarryBytes != 0u)
            {
                // finish the pixel split across packets
                const uint32_t take = std::min<uint32_t>(bytesPerPixel - m_uploadCarryBytes, sizeBytes);
                std::memcpy(m_uploadCarry.data() + m_uploadCarryBytes, data, take);
                m_uploadCarryBytes += take;
                offset = take;
                if (m_uploadCarryBytes < bytesPerPixel)
                    return true;
                m_uploadCarryBytes = 0u;
                stage.assign(m_uploadCarry.data(), m_uploadCarry.data() + bytesPerPixel);
            }
            const uint32_t whole = (sizeBytes - offset) / bytesPerPixel;
            const uint32_t carried = stage.empty() ? 0u : 1u;
            pixels = std::min<uint32_t>(remaining, carried + whole);
            const uint32_t fromData = pixels - carried;
            if (carried)
            {
                stage.insert(stage.end(), data + offset, data + offset + fromData * bytesPerPixel);
                src = stage.data();
            }
            else
                src = data + offset;
            offset += fromData * bytesPerPixel;
            if (first + pixels < m_transferState.totalPixels && offset < sizeBytes)
            {
                m_uploadCarryBytes = sizeBytes - offset;
                std::memcpy(m_uploadCarry.data(), data + offset, m_uploadCarryBytes);
            }
        }
        else
            pixels = std::min<uint32_t>(remaining, inBits == 8u ? sizeBytes : sizeBytes * 2u);
        if (pixels != 0u)
        {
            const uint32_t row0 = first / rrw, row1 = (first + pixels - 1u) / rrw;
            const PageSpan dst = pageSpan(dbp, dbw, dpsm, dsax, dsay + row0, dsax + rrw - 1u, dsay + row1);
            if (g.nativeGl.vramFree)
            {
                if (g.nativeGl.hasDirtySurfaceOnPages(dst.first, dst.count))
                {
                    g.flushWrites(m_vram);
                    g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, dst.first, dst.count);
                }
                g.nativeGl.invalidatePages(dst.first, dst.count);
            }
            else if (g.nativeGl.spanOverlapsActive(dst.first, dst.count))
            {
                g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
            }
            // queued primitives that write these pages, or sample these blocks, go first
            if (!g.prims.empty() &&
                (anyPage(g.drawWritePages, dst) ||
                 (anyPage(g.drawReadPages, dst) &&
                  havenEachBlock(dbp, dbw, dpsm, dsax, dsay + row0, dsax + rrw - 1u, dsay + row1,
                                 [&](uint32_t b) { return g.drawReadBlocks.test(b & 16383u); }))))
                g.flushDraws(m_vram, 31);
            g.addUpload(m_vram, dpsm, dbp, dbw, dsax, dsay, rrw, m_transfer.trxreg.rrh, first, pixels, inBits, src, dst);
            if (g.pcXferActive)
            {
                if (((first * inBits) & 7u) != 0u)
                {
                    g.pcXferActive = false;
                }
                else
                {
                    const size_t chunkBytes = (static_cast<size_t>(pixels) * inBits + 7u) / 8u;
                    g.pcXferBuf.insert(g.pcXferBuf.end(), src, src + chunkBytes);
                }
            }
        }
        m_transferState.copiedPixels = first + pixels;
        if (m_transferState.copiedPixels >= m_transferState.totalPixels)
        {
            if (g.pcXferActive)
            {
                g.nativeGl.recordPcUpload(g.pcXferDbp, g.pcXferDbw, g.pcXferPsm, g.pcXferW, g.pcXferH,
                                          g.pcXferFirst, g.pcXferCount, g.pcXferBuf.data(), g.pcXferBuf.size());
                g.pcXferActive = false;
            }
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            m_uploadCarryBytes = 0u;
        }
        else
        {
            m_transferState.x = dsax + m_transferState.copiedPixels % rrw;
            m_transferState.y = dsay + m_transferState.copiedPixels / rrw;
        }
        return true;
    }
    case Command::Kind::WriteVram:
    {
        const uint32_t *a = command.args;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const PageSpan ws = pageSpan(a[1], a[2], a[0], a[3], a[4], a[3], a[4]);
            g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, ws.first, ws.count);
            g.nativeGl.invalidatePages(ws.first, ws.count);
            if (havenPendingTouches(g, ws, true))
                g.flushDraws(m_vram, 32);
        }
        WriteVramNow(a[0], a[1], a[2], a[3], a[4], a[5]);
        return true;
    }
    case Command::Kind::TextureFlush:
        return true; // the GPU never samples stale memory
    case Command::Kind::ClearFramebuffer:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const GSContext &context = command.context;
        const uint32_t rgba = command.args[0];
        const uint8_t psm = context.frame.psm;
        if (context.frame.fbw == 0u || (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 && psm != GS_PSM_CT16 && psm != GS_PSM_CT16S))
            return true;
        const uint32_t x0 = context.scissor.x0, x1 = std::max<uint32_t>(x0, context.scissor.x1);
        const uint32_t y0 = context.scissor.y0, y1 = std::max<uint32_t>(y0, context.scissor.y1);
        uint8_t r = static_cast<uint8_t>(rgba), gg = static_cast<uint8_t>(rgba >> 8), b = static_cast<uint8_t>(rgba >> 16),
                a = static_cast<uint8_t>(rgba >> 24);
        if ((context.fba & 1ull) != 0ull && psm != GS_PSM_CT24)
            a |= 0x80u;
        const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
        const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
        const bool sixteen = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
        const uint32_t maskBits = sixteen ? static_cast<uint16_t>(context.frame.fbmsk) : context.frame.fbmsk;
        const uint32_t source = sixteen ? encodeFramePixelPSMCT16(r, gg, b, a) : havenPack(r, gg, b, a);
        const PageSpan clrSpan = pageSpan(fbp, fbw, psm, x0, y0, x1, y1);
        if (havenPendingTouches(g, clrSpan, true))
            g.flushDraws(m_vram, 33);
        if (g.nativeGl.vramFree && g.dirty.empty())
        {
            const uint32_t clearW = fbw * 64u;
            const uint32_t clearH = std::min<uint32_t>(1024u, y1 + 1u);
            const PageSpan surfSpan = pageSpan(fbp, fbw, GS_PSM_CT32, 0u, 0u, clearW - 1u, clearH - 1u);
            if (g.nativeGl.clearColorSurfaceDirect(g.gl, g.bufVram, g.bufSnap, g.bufTables,
                                                   fbp, fbw, psm, x0, y0, x1, y1, maskBits, r, gg, b, a,
                                                   surfSpan.first, surfSpan.count,
                                                   [&](uint32_t, uint32_t) { g.flushWrites(m_vram); }))
                return true;
        }
        g.flushWrites(m_vram);
        g.nativeGl.materializePages(g.gl, g.bufVram, g.bufSnap, g.bufTables, clrSpan.first, clrSpan.count);
        g.snapValid = false;
        g.gl.UseProgram(g.progClear);
        g.bindCommon();
        g.gl.Uniform4ui(g.uClearF, psm, fbp, fbw, source);
        g.gl.Uniform4ui(g.uClearRect, x0, y0, x1, y1);
        g.gl.Uniform1ui(g.uClearMask, maskBits);
        g.qBegin(HavenGsGpu::kGClear);
        g.gl.DispatchCompute((x1 - x0 + 16u) / 16u, (y1 - y0 + 16u) / 16u, 1);
        g.barrier();
        g.qEnd();
        g.gpuWait(HavenGsGpu::kTGpuOther);
        g.nativeGl.invalidatePages(clrSpan.first, clrSpan.count);
        g.nativeGl.bumpPages(clrSpan.first, clrSpan.count);
        return true;
    }
    case Command::Kind::CaptureFrame:
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!g.prims.empty())
                g.flushDraws(m_vram, 34);
            bool directDone = false;
            {
                std::lock_guard<std::mutex> dlock(g_havenDirectPresent.mtx);
                directDone = g_havenDirectPresent.enabled;
            }
            if (directDone)
            {
                if (!g.nativeGl.vramFree)
                {
                    g.nativeGl.endPass(g.gl, g.bufVram, g.bufSnap, g.bufTables);
                    g.flushWrites(m_vram);
                }
                if (g.captureDirectPresent(command.display))
                {
                    // Zero-readback GPU presentation succeeded (and zero bufVram round-trip in VRAM-free mode!).
                }
                else
                {
                    g.flushWrites(m_vram);
                    g.nativeGl.materializeAll(g.gl, g.bufVram, g.bufSnap, g.bufTables);
                    GSPresentationRequest shown{};
                    if (!g.captureAsync(command.display, m_captureScratch, shown))
                        return true;
                    std::lock_guard<std::mutex> captureLock(m_captureMutex);
                    m_capturedVram.swap(m_captureScratch);
                    m_capturedDisplay = shown;
                }
            }
            else
            {
                g.flushWrites(m_vram);
                g.nativeGl.materializeAll(g.gl, g.bufVram, g.bufSnap, g.bufTables);
                GSPresentationRequest shown{};
                if (!g.captureAsync(command.display, m_captureScratch, shown))
                    return true;
                std::lock_guard<std::mutex> captureLock(m_captureMutex);
                m_capturedVram.swap(m_captureScratch);
                m_capturedDisplay = shown;
            }
        }
        g.printStats();
        return true;
    }
    case Command::Kind::HavenReadback:
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        g.flushWrites(m_vram);
        g.nativeGl.materializeAll(g.gl, g.bufVram, g.bufSnap, g.bufTables);
        g.flushDraws(m_vram, 35);
        g.readback(m_vram);
        return true;
    }
    }
    return false;
}

void havenSetDirectPresentEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
    g_havenDirectPresent.enabled = enabled;
}

bool havenAcquireDirectPresent(unsigned int &outTexId, uint32_t &outWidth, uint32_t &outHeight,
                               void (*waitSyncFn)(void *, unsigned int, uint64_t))
{
    std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
    if (!g_havenDirectPresent.enabled || g_havenDirectPresent.texId == 0u ||
        g_havenDirectPresent.width == 0u || g_havenDirectPresent.height == 0u)
        return false;
    if (waitSyncFn && g_havenDirectPresent.fence && g_havenDirectPresent.seq != g_havenDirectPresent.lastWaitedSeq)
    {
        waitSyncFn(g_havenDirectPresent.fence, 0u, 0xFFFFFFFFFFFFFFFFull);
        g_havenDirectPresent.lastWaitedSeq = g_havenDirectPresent.seq;
    }
    outTexId = g_havenDirectPresent.texId;
    outWidth = g_havenDirectPresent.width;
    outHeight = g_havenDirectPresent.height;
    return true;
}

void havenAcquireHudMask(unsigned int &outTex, float (&outRect)[4], bool &outWorld) // HDR (patch 52)
{
    std::lock_guard<std::mutex> lock(g_havenDirectPresent.mtx);
    outTex = g_havenDirectPresent.hudTex;
    outWorld = g_havenDirectPresent.hudWorld;
    std::copy(std::begin(g_havenDirectPresent.hudRect), std::end(g_havenDirectPresent.hudRect), std::begin(outRect));
}

bool havenAcquireDirectPresentPair(unsigned int &outCurTexId, unsigned int &outPrevTexId,
                                   uint32_t &outWidth, uint32_t &outHeight, uint64_t &outSeq,
                                   std::chrono::steady_clock::time_point &outPubTime, uint64_t previous,
                                   void (*waitSyncFn)(void *, unsigned int, uint64_t))
{
    std::unique_lock<std::mutex> lock(g_havenDirectPresent.mtx);
    // At 60 Hz a slightly late GS publish can cause a repeat followed by a skip.
    // Give only an already displayed frame a short grace period, releasing the
    // mutex for the producer. Never delay new frames or interpolated presentation.
    if (previous && previous == g_havenDirectPresent.seq && g_havenDirectPresent.enabled)
        g_havenDirectPresent.ready.wait_for(lock, std::chrono::microseconds(1500), [previous] {
            return previous != g_havenDirectPresent.seq || !g_havenDirectPresent.enabled;
        });
    if (!g_havenDirectPresent.enabled || g_havenDirectPresent.texId == 0u ||
        g_havenDirectPresent.width == 0u || g_havenDirectPresent.height == 0u)
        return false;
    if (waitSyncFn && g_havenDirectPresent.fence && g_havenDirectPresent.seq != g_havenDirectPresent.lastWaitedSeq)
    {
        waitSyncFn(g_havenDirectPresent.fence, 0u, 0xFFFFFFFFFFFFFFFFull);
        g_havenDirectPresent.lastWaitedSeq = g_havenDirectPresent.seq;
    }
    outCurTexId = g_havenDirectPresent.texId;
    outWidth = g_havenDirectPresent.width;
    outHeight = g_havenDirectPresent.height;
    outSeq = g_havenDirectPresent.seq;
    outPubTime = g_havenDirectPresent.pubTime;
    if (g_havenDirectPresent.prevTexId != 0u &&
        g_havenDirectPresent.prevWidth == g_havenDirectPresent.width &&
        g_havenDirectPresent.prevHeight == g_havenDirectPresent.height)
        outPrevTexId = g_havenDirectPresent.prevTexId;
    else
        outPrevTexId = 0u;
    return true;
}
