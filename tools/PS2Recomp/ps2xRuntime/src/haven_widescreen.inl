// haven-local: True widescreen / ultrawide (Item #15) - game side.
//
// 1. Camera (Hor+): NUCAMERA (0x60 bytes) = mtx[0x40], fov +0x40, aspect +0x44, near +0x48, far +0x4C.
//    NuCameraSetEx (0x114c90) builds all three projection matrices (and from them the culling frustum
//    planes used by NuCameraClipTestSphere etc.) as m00 = aspect * cot(fov/2), m11 = cot(fov/2).
//    Dividing +0x44 by the widescreen factor widens the horizontal view and the culling frustum while
//    the vertical view stays exactly as on PS2. The 3D picture still lands in the 640-unit GS screen
//    (squeezed); the GL targets are rendered `factor` times wider and presented at 4:3 * factor.
//    -> applied from havenCameraFarClipHook (haven_view_distance_hooks.inl, same function).
//
// 2. HUD / menus / text: Nu2's integer 2D primitives (NuRndrRect2di, NuRndrRectUV2di, ...) write GS PACKED
//    packets with absolute 12.4 x coordinates. The gsCloseGifPacket (0x188608) hook squeezes the packet's
//    XYZ x values by 1/factor around the screen centre (PS2_VCNTR_X * 16), so 2D keeps its 4:3 proportions.
//    Which packets: decided from the hook's own return address (gsCloseGifPacket is a leaf, so $ra is the
//    primitive that closes the packet). A flag set by a wrapper around the primitive is NOT reliable: the
//    recompiled code can suspend mid-function (e.g. in the material/CLUT setup of the first sprite after a
//    texture switch) and resume without the wrapper, which left exactly those sprites unsqueezed.
//    Single primitives that cover the whole screen width (fades, menu dimming) stay full width.
//    Screen effects (shadow composite, screen copies via NuRndrRectUVStream) build their own packets and
//    are never touched.
//    Font glyphs are written by NuFntPrintChar (0x13a848) straight into the open packet (two vertices,
//    x at +16 and +48), so they are fixed right after each glyph.
//    2D elements that mark a 3D position (navigation / jewel / bunker carets, jet-pack target box,
//    glass debris, rain drops) are squeezed around their own centre instead, so they stay on target.
//
// Switches: aspectRatio / hudKeep43 in saves/pc_settings.ini; PS2X_WIDESCREEN_HUD=0 disables the HUD part.
#pragma once

#include "haven_gfx_settings.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{
    constexpr uint32_t kWsPs2RezW      = 0x39BB84u; // PS2_REZ_W (pixels)
    constexpr uint32_t kWsPs2VcntrX    = 0x39BB8Cu; // PS2_VCNTR_X (GS screen centre, pixels)
    constexpr uint32_t kWsGifTagPtr    = 0x39C0F0u; // tag address saved by gsBeginGifPacket
    constexpr uint32_t kWsRndrStream2d = 0x37B124u; // rndrstream_2d (+4 = write pointer)

    // Set only by the 3D-anchored drawer wrappers: 2 = squeeze around the element's own centre.
    int g_havenWs2dMode = 0;

    // Nu2 integer 2D primitives (address ranges from recomp_output):
    //   0x12ed08..0x12fb9c  NuRndrRect2di, NuRndrGradRect2di, NuRndrRectUV2di, NuRndrRectZUV2di
    //   0x12fe00..0x130cec  NuRndrLine2di, NuRndrLineRect2di, NuRndrTri2di, NuRndrTriStrip2di, NuRndrLineStrip2di
    //   (0x12fba0 NuRndrRectUVStream sits in between and is used for screen copies -> excluded)
    inline bool havenWsIs2dPrimCaller(uint32_t ra)
    {
        return (ra >= 0x12ed08u && ra < 0x12fb9cu) || (ra >= 0x12fe00u && ra < 0x130cecu);
    }

    inline bool havenWsTraceOn()
    {
        static const bool on = []() {
            const char *e = std::getenv("PS2X_WIDESCREEN_TRACE");
            return e && e[0] == '1';
        }();
        return on;
    }

    inline uint32_t havenWsRd32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0;
        std::memcpy(&v, rdram + (addr & 0x03FFFFFFu), 4);
        return v;
    }

    inline void havenWsWr32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & 0x03FFFFFFu), &v, 4);
    }

    inline bool havenWsHudEnabled()
    {
        static const bool envOff = []() {
            const char *e = std::getenv("PS2X_WIDESCREEN_HUD");
            return e && e[0] == '0';
        }();
        return !envOff;
    }

    inline float havenWsHudFactorNow()
    {
        if (!havenWsHudEnabled())
            return 1.0f;
        return havenHudFactor();
    }

    inline uint32_t havenWsScreenCentreX(const uint8_t *rdram)
    {
        const uint32_t c = havenWsRd32(rdram, kWsPs2VcntrX);
        return (c > 0u && c < 4096u) ? (c << 4) : (2048u << 4);
    }

    inline uint32_t havenWsScreenWidth16(const uint8_t *rdram)
    {
        const uint32_t w = havenWsRd32(rdram, kWsPs2RezW);
        return (w >= 256u && w <= 2048u) ? (w << 4) : (640u << 4);
    }

    inline uint32_t havenWsSqueeze(uint32_t word, float pivot, float inv)
    {
        const float x = static_cast<float>(word & 0xFFFFu);
        const long nx = std::lround(pivot + (x - pivot) * inv);
        return (word & 0xFFFF0000u) | static_cast<uint32_t>(std::clamp<long>(nx, 0, 0xFFFF));
    }

    // haven-local (patch 52): while the window shows HDR, 2D text / dials / menus are tagged so that the HDR step leaves
    // them at normal brightness. The tag sits in the top 16 bits of the vertex quadword, which the GS ignores in PACKED
    // mode; GS::writeRegisterPacked turns it into GSDrawState::havenHud. Nothing is written while HDR is not shown.
    inline bool havenHdrTagOn() { return havenGfxSettings().hdrActive.load(std::memory_order_relaxed) != 0; }
    inline void havenHdrTagVertex(uint8_t *rdram, uint32_t q)
    {
        const uint16_t tag = 0x4855u;
        std::memcpy(rdram + ((q + 14u) & 0x03FFFFFFu), &tag, 2);
    }

    // Squeeze the XYZ x values of one closed PACKED GIF packet [tag, end) (and tag them for HDR).
    void havenWsFixGifPacket(uint8_t *rdram, uint32_t tag, uint32_t end, int mode, float factor, bool hdrTag)
    {
        if (tag < 0x1000u || end <= tag + 16u || (end - tag) > 0x20000u || ((end - tag) & 0xFu) != 0u)
            return;
        uint64_t lo = 0, hi = 0;
        std::memcpy(&lo, rdram + (tag & 0x03FFFFFFu), 8);
        std::memcpy(&hi, rdram + ((tag + 8u) & 0x03FFFFFFu), 8);
        const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 0x3u);
        if (flg != 0u) // only PACKED
            return;
        uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
        if (nreg == 0u)
            nreg = 16u;
        uint8_t regs[16];
        for (uint32_t i = 0; i < 16u; ++i)
            regs[i] = static_cast<uint8_t>((hi >> (4u * i)) & 0xFu);

        constexpr uint32_t kMaxXs = 2048u;
        uint32_t xs[kMaxXs];
        uint32_t nx = 0;
        uint32_t minX = 0xFFFFu, maxX = 0u;
        uint32_t idx = 0;
        for (uint32_t q = tag + 16u; q + 16u <= end && nx < kMaxXs; q += 16u, ++idx)
        {
            const uint8_t r = regs[idx % nreg];
            bool isXyz = (r == 0x4u || r == 0x5u || r == 0xCu || r == 0xDu);
            if (r == 0xEu) // A+D: address byte in the upper doubleword
            {
                const uint32_t a = havenWsRd32(rdram, q + 8u) & 0xFFu;
                isXyz = (a == 0x4u || a == 0x5u || a == 0xCu || a == 0xDu);
            }
            if (!isXyz)
                continue;
            const uint32_t x = havenWsRd32(rdram, q) & 0xFFFFu;
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            xs[nx++] = q;
        }
        if (nx == 0u)
            return;
        if (hdrTag)
            for (uint32_t i = 0; i < nx; ++i)
                havenHdrTagVertex(rdram, xs[i]);
        if (factor <= 1.001f)
            return;

        const float c = static_cast<float>(havenWsScreenCentreX(rdram));
        const float halfW = 0.5f * static_cast<float>(havenWsScreenWidth16(rdram));
        // A single full-width primitive (fade, menu dimming) keeps covering the whole wide picture.
        if (nx <= 4u && static_cast<float>(minX) <= c - 0.94f * halfW && static_cast<float>(maxX) >= c + 0.94f * halfW)
            return;

        const float pivot = (mode == 2) ? 0.5f * (static_cast<float>(minX) + static_cast<float>(maxX)) : c;
        const float inv = 1.0f / factor;
        for (uint32_t i = 0; i < nx; ++i)
            havenWsWr32(rdram, xs[i], havenWsSqueeze(havenWsRd32(rdram, xs[i]), pivot, inv));
    }

    // gsCloseGifPacket (0x188608): a0 = end of packet; the tag address was saved by gsBeginGifPacket.
    void havenWsTraceUnsqueezed(uint8_t *rdram, uint32_t ra, uint32_t tag, uint32_t end)
    {
        // PS2X_WIDESCREEN_TRACE=1: name each code address that closes an unsqueezed 2D-looking packet once.
        static uint32_t seen[96];
        static int nSeen = 0;
        if (nSeen >= 96)
            return;
        for (int i = 0; i < nSeen; ++i)
            if (seen[i] == ra)
                return;
        uint64_t lo = 0;
        std::memcpy(&lo, rdram + (tag & 0x03FFFFFFu), 8);
        const uint32_t prim = static_cast<uint32_t>((lo >> 47) & 7u);
        const uint32_t flg = static_cast<uint32_t>((lo >> 58) & 3u);
        if (flg != 0u || ((lo >> 46) & 1u) == 0u || end <= tag + 16u)
            return;
        seen[nSeen++] = ra;
        std::fprintf(stderr, "[haven-widescreen] unsqueezed 2D packet closed from ra=0x%06x prim=%u qwords=%u\n",
                     ra, prim, (end - tag) / 16u - 1u);
    }

    void havenWsCloseGifHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        const bool fromPrim = havenWsIs2dPrimCaller(ra);
        const int mode = (g_havenWs2dMode == 2) ? 2 : (fromPrim ? 1 : 0);
        const uint32_t tag = havenWsRd32(rdram, kWsGifTagPtr);
        const uint32_t end = GPR_U32(ctx, 4);
        gsCloseGifPacket_0x188608(rdram, ctx, runtime);
        const float f = havenWsHudFactorNow();
        const bool hdrTag = havenHdrTagOn();
        if (f <= 1.001f && !hdrTag)
            return;
        if (mode != 0)
            havenWsFixGifPacket(rdram, tag, end, mode, f, hdrTag);
        else if (havenWsTraceOn())
            havenWsTraceUnsqueezed(rdram, ra, tag, end);
    }

    // NuFntPrintChar (0x13a848): one glyph = 2 vertices of (ST qword, XYZ2 qword) -> 64 bytes,
    // x at +16 and +48. Only when not already inside a 2D primitive / anchored drawer (whose packet
    // close would squeeze it a second time).
    void havenWsFntCharHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float f = (g_havenWs2dMode == 0) ? havenWsHudFactorNow() : 1.0f;
        const uint32_t stream = havenWsRd32(rdram, kWsRndrStream2d);
        const bool hdrTag = havenHdrTagOn();
        const bool okStream = (f > 1.001f || hdrTag) && stream >= 0x1000u && stream < 0x03FFFF00u;
        const uint32_t before = okStream ? havenWsRd32(rdram, stream + 4u) : 0u;
        NuFntPrintChar_0x13a848(rdram, ctx, runtime);
        if (!okStream || before < 0x1000u)
            return;
        const uint32_t after = havenWsRd32(rdram, stream + 4u);
        if (after - before != 64u)
            return;
        if (hdrTag)
        {
            havenHdrTagVertex(rdram, before + 16u);
            havenHdrTagVertex(rdram, before + 48u);
        }
        if (f <= 1.001f)
            return;
        const float c = static_cast<float>(havenWsScreenCentreX(rdram));
        const float inv = 1.0f / f;
        havenWsWr32(rdram, before + 16u, havenWsSqueeze(havenWsRd32(rdram, before + 16u), c, inv));
        havenWsWr32(rdram, before + 48u, havenWsSqueeze(havenWsRd32(rdram, before + 48u), c, inv));
    }

    // FrPlanetRndrOT (0x21c940) clears the Z-buffer behind each planet with NuRndrClearMtlRect
    // (0x122780) before the skybox clouds draw over it. The game derives the rect height from the
    // horizontal screen radius (h = w / 2, assuming 4:3). Under Hor+ widescreen, w shrinks by
    // 1/factor while the planet's vertical radius is unchanged, leaving the top and bottom caps of
    // the planet's Z-buffer uncleared. Scale h back up by factor around the rect's vertical centre.
    void havenWsPlanetZClearHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float f = havenWidescreenFactor();
        const uint32_t ra = GPR_U32(ctx, 31);
        if (ctx->pc == 0x122780u && f > 1.001f && ra >= 0x21C940u && ra < 0x21D8B0u)
        {
            const int32_t y0 = GPR_S32(ctx, 5);
            const int32_t h = GPR_S32(ctx, 7);
            if (h > 0)
            {
                const int32_t newH = static_cast<int32_t>(std::lround(static_cast<double>(h) * f));
                const int32_t newY0 = y0 - (newH - h) / 2;
                SET_GPR_S32(ctx, 5, newY0);
                SET_GPR_S32(ctx, 7, newH);
            }
        }
        NuRndrClearMtlRect_0x122780(rdram, ctx, runtime);
    }

    // levdoom_RLFX_Doom (0x20047b8) and levalien_RLFX_Alien (0x2107d48) perform manual per-beetle
    // frustum culling for the scarab/bug swarms by copying NuCameraGetViewMtx(), dividing column 0
    // (X) by a hardcoded 4:3 horizontal frustum half-width (0x200993c / 0x21095d4), and testing
    // fabs(x') < z'. Right after building that culling matrix, both functions call NuMtxSetIdentity
    // (0x10b070) at $ra=0x2004980 ($s2=mtx) / $ra=0x2108464 ($s1=mtx). Dividing column 0 by
    // havenWidescreenFactor() widens the horizontal culling frustum to match Hor+ widescreen.
    void havenWsSwarmCullHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        if (ra == 0x2004980u || ra == 0x2108464u)
        {
            const float f = havenWidescreenFactor();
            if (f > 1.001f)
            {
                const uint32_t mtxAddr = (ra == 0x2004980u) ? GPR_U32(ctx, 18) : GPR_U32(ctx, 17);
                if (mtxAddr >= 0x10000u && mtxAddr < 0x03FFFF00u)
                {
                    const float inv = 1.0f / f;
                    for (uint32_t row = 0; row < 4u; ++row)
                    {
                        const uint32_t off = (mtxAddr + row * 16u) & 0x03FFFFFFu;
                        float v = 0.0f;
                        std::memcpy(&v, rdram + off, 4);
                        v *= inv;
                        std::memcpy(rdram + off, &v, 4);
                    }
                }
            }
        }
        NuMtxSetIdentity_0x10b070(rdram, ctx, runtime);
    }

    // Wrapper for game drawers whose 2D marks a 3D position: squeeze around the element's own centre.
    // (If the drawer suspends mid-way, its continuation falls back to centre squeeze - rare, cosmetic.)
    template <void (*Orig)(uint8_t *, R5900Context *, PS2Runtime *)>
    void havenWsAnchoredHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int prev = g_havenWs2dMode;
        g_havenWs2dMode = 2;
        Orig(rdram, ctx, runtime);
        g_havenWs2dMode = prev;
    }

    // Camera part, called from havenCameraFarClipHook around NuCameraSetEx.
    // Returns true (and the original value) when NUCAMERA::aspect (+0x44) was patched.
    inline bool havenWsPatchCameraAspect(uint8_t *rdram, uint32_t camAddr, float &origAspect)
    {
        const float f = havenWidescreenFactor();
        if (f <= 1.001f || camAddr < 0x10000u || camAddr >= 0x03FFFF00u)
            return false;
        std::memcpy(&origAspect, rdram + ((camAddr + 0x44u) & 0x03FFFFFFu), 4);
        if (!std::isfinite(origAspect) || origAspect <= 0.01f || origAspect > 100.0f)
            return false;
        // Star field, shadow pass, coloured fog and camera lock pass the global camera (0x37B240) or a copy of it,
        // which this hook has already widened. Widening it again squeezed what they (and later passes) draw.
        static float s_lastWide = 0.0f;
        if (origAspect == s_lastWide)
            return false;
        const float na = origAspect / f;
        s_lastWide = na;
        std::memcpy(rdram + ((camAddr + 0x44u) & 0x03FFFFFFu), &na, 4);
        return true;
    }

    // PS2X_WIDESCREEN_TRACE=1: how often the side planes at 0x61E1A0 are narrower than the camera's picture
    // (half-width at fov 0.75: 4:3 = 0.5247, 16:9 = 0.6995). Must stay 0. See patch 49.
    inline void havenWsTraceCamera(const uint8_t *rdram)
    {
        static uint32_t calls = 0, narrow = 0;
        ++calls;
        float nx = 0.0f, nz = 0.0f, fov = 0.0f, aspect = 0.0f;
        std::memcpy(&nx, rdram + 0x61E1A4u, 4);
        std::memcpy(&nz, rdram + 0x61E1C0u, 4);
        std::memcpy(&fov, rdram + 0x37B280u, 4);
        std::memcpy(&aspect, rdram + 0x37B284u, 4);
        const float tanX = nx > 0.0f ? nz / nx : 0.0f;
        const float want = aspect > 0.0f ? std::tan(0.5f * fov) / aspect : 0.0f;
        if (tanX < want * 0.98f)
            ++narrow;
        if (calls % 600u == 0u)
        {
            std::fprintf(stderr, "[haven-widescreen] camera: %u calls, %u with narrow side planes; last tan %.4f, wanted %.4f\n",
                         calls, narrow, tanX, want);
            calls = narrow = 0;
        }
    }

    inline void havenInstallWidescreenHooks(PS2Runtime &runtime)
    {
        int ok = 0, n = 0;
        auto reg = [&](uint32_t addr, void (*fn)(uint8_t *, R5900Context *, PS2Runtime *)) {
            ++n;
            if (runtime.registerFunction(addr, fn))
                ++ok;
        };
        reg(0x188608u, havenWsCloseGifHook);
        reg(0x13a848u, havenWsFntCharHook);
        reg(0x122780u, havenWsPlanetZClearHook);
        reg(0x10b070u, havenWsSwarmCullHook);
        // Drawers whose 2D marks a 3D position
        reg(0x30f0a8u, havenWsAnchoredHook<DrawNaviCarets_0x30f0a8>);
        reg(0x30f818u, havenWsAnchoredHook<DrawJewelCarets_0x30f818>);
        reg(0x30fe88u, havenWsAnchoredHook<DrawBunkerCarets_0x30fe88>);
        reg(0x23b468u, havenWsAnchoredHook<JPDrawTargetBox2d_0x23b468>);
        reg(0x1ac0e0u, havenWsAnchoredHook<DebrisDrawGlass_0x1ac0e0>);
        reg(0x1ee1c0u, havenWsAnchoredHook<NuRainDrawDrop_0x1ee1c0>);
        std::fprintf(stderr, "[haven-widescreen] hooks %d/%d registered (aspect mode %d, factor %.3f, hud %s)\n",
                     ok, n, havenGfxSettings().aspectMode.load(), havenWidescreenFactor(),
                     (havenWsHudEnabled() && havenGfxSettings().hudKeep43.load()) ? "4:3" : "stretch");
    }
}
