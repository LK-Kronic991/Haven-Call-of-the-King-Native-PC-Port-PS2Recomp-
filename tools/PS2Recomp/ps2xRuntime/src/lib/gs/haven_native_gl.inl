// haven-local: Native PC OpenGL 4.3 hardware rasterizer + GPU texture cache inside HavenGsGpu.
// Included by tools/gpu/haven_gs_gpu.inl.
//
// Replaces 16x16 CPU tile binning + software-style compute rasterization with real OpenGL hardware
// rasterization (VBO + FBO + cached GL_TEXTURE_2D textures + dual-source alpha blending + hardware
// depth test + hardware scissor), while staying 100% coherent with HavenGsGpu's 4 MB PS2 VRAM
// (bufVram) via fast GPU-only load/store passes (~15 us) so any unsupported GS feature, 2D/UI/blur
// effect, or non-native VU1 renderer falls back seamlessly to the existing compute/CPU GS path.
//
// Controls:
//   PS2X_NATIVE_GL=0      Disable hardware GL rasterizer (use compute GS fallback).
//   PS2X_NATIVE_GL_ALL=1  Also route eligible regular GS triangles (Command::Kind::Submit) through GL.
//   PS2X_VRAM_FREE=0      Revert to eager bufVram load/store/upload/CLUT round trips (default: 1 = VRAM-free normal frames).

#include "runtime/gs/haven_native_draw.h"
#include "haven_gfx_settings.h"
#include <algorithm>
#include <chrono>
#include <deque>
#include <string>
#include <tuple>
#include <unordered_set>

namespace HavenNativeGlNS
{
    inline bool havenVramFreeOn()
    {
        static const bool on = []()
        {
            const char *v = std::getenv("PS2X_VRAM_FREE");
            return !(v && v[0] == '0');
        }();
        return on;
    }

    struct GlVert
    {
        float x, y, z;
        float s, t, q;
        uint32_t rgba;
        uint32_t fog; // low 8 bits = PS2 fog factor (0..255)
    };
    static_assert(sizeof(GlVert) == 32u, "GlVert layout");

    struct GlStateKey
    {
        uint32_t texId;      // 0 = untextured, else GLuint texture handle
        uint16_t scx0, scy0, scx1, scy1;
        uint16_t clampMinU, clampMaxU, clampMinV, clampMaxV; // only set when wrapU/V >= 2
        uint8_t linear;      // 0 = nearest, 1 = linear
        uint8_t wrapU, wrapV;// 0 = repeat, 1 = clamp, 2 = region_clamp, 3 = region_repeat
        uint8_t tfx, tcc;    // 0 = modulate, 1 = decal, 2 = highlight, 3 = highlight2
        uint8_t ztest;       // 0 = NEVER, 1 = ALWAYS, 2 = GEQUAL, 3 = GREATER
        uint8_t zmask;       // 0 = write Z, 1 = no Z write
        uint8_t colMask;     // bit0=R, bit1=G, bit2=B, bit3=A (1 = write, 0 = mask)
        uint8_t blendMode;   // 0 = off, 1..15 = HW GL_BLEND modes, 16 = exact uDstCopy blend (alphaReg)
        uint8_t blendFix;    // 0 = use As, else 1 + fixAlpha (for csel == 2)
        uint8_t ate, atst, aref, afail;
        uint8_t date, datm, fba, fge;
        uint8_t fogR, fogG, fogB, alphaReg;
        bool operator==(const GlStateKey &o) const { return std::memcmp(this, &o, sizeof(*this)) == 0; }
    };

    struct GlDrawCmd
    {
        GlStateKey key;
        uint32_t first;
        uint32_t count;
    };

    struct TexCacheKey
    {
        uint32_t tbp0, tbw, tpsm, texW, texH, texa;
        uint64_t texGen;
        uint32_t clutKeyLo, clutKeyHi; // for indexed: (cbp, cpsm/csm/csa) or clutSlot; 0 for non-indexed
        uint64_t clutGen;
        bool operator==(const TexCacheKey &o) const
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && tpsm == o.tpsm &&
                   texW == o.texW && texH == o.texH && texa == o.texa &&
                   texGen == o.texGen && clutKeyLo == o.clutKeyLo &&
                   clutKeyHi == o.clutKeyHi && clutGen == o.clutGen;
        }
    };

    struct TexCacheKeyHash
    {
        size_t operator()(const TexCacheKey &k) const
        {
            uint64_t h = 1469598103934665603ull;
            auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
            mix(static_cast<uint64_t>(k.tbp0) | (static_cast<uint64_t>(k.tbw) << 32));
            mix(static_cast<uint64_t>(k.tpsm) | (static_cast<uint64_t>(k.texW) << 32));
            mix(static_cast<uint64_t>(k.texH) | (static_cast<uint64_t>(k.texa) << 32));
            mix(k.texGen);
            mix(static_cast<uint64_t>(k.clutKeyLo) | (static_cast<uint64_t>(k.clutKeyHi) << 32));
            mix(k.clutGen);
            return static_cast<size_t>(h ^ (h >> 33));
        }
    };

    struct TexCacheEntry
    {
        GLuint tex = 0;
        uint32_t w = 0, h = 0;
        uint64_t lastUsed = 0;
        TexCacheKey key{};
    };

    static const char kLoadTargetVs[] = R"GLSL(#version 430
void main()
{
    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
)GLSL";

    static const char kLoadTargetFsBody[] = R"GLSL(
uniform uvec4 uTarget;  // fbp, fpsm, fbw, zbp
uniform uvec4 uTarget2; // zpsm, fbW, fbH, flags (bit0=loadColor, bit1=loadDepth)
uniform vec2 uLoadScaleInv;
layout(location = 0) out vec4 oColor;
void main()
{
    uint x = min(uint(floor(gl_FragCoord.x * uLoadScaleInv.x)), max(uTarget2.y, 1u) - 1u);
    uint y = min(uint(floor(gl_FragCoord.y * uLoadScaleInv.y)), max(uTarget2.z, 1u) - 1u);
    uint flags = uTarget2.w;
    if ((flags & 1u) != 0u)
    {
        uint rawC = readPx(uTarget.y, uTarget.x, uTarget.z, x, y);
        oColor = vec4(float(rawC & 0xFFu), float((rawC >> 8) & 0xFFu), float((rawC >> 16) & 0xFFu), float(rawC >> 24)) / 255.0;
    }
    else
    {
        oColor = vec4(0.0);
    }
    if ((flags & 2u) != 0u)
    {
        uint rawZ = readPx(uTarget2.x, uTarget.w, uTarget.z, x, y);
        if (uTarget2.x == 0x31u)
            gl_FragDepth = float(rawZ & 0xFFFFFFu) / 16777216.0;
        else
            gl_FragDepth = float(double(rawZ) / 4294967296.0lf);
    }
    else
    {
        gl_FragDepth = 0.0;
    }
}
)GLSL";

    static const char kStoreTargetCsBody[] = R"GLSL(
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uTexColor;
layout(binding = 1) uniform sampler2D uTexDepth;
uniform uvec4 uTarget;  // fbp, fpsm, fbw, zbp
uniform uvec4 uTarget2; // zpsm, fbW, fbH, flags (bit0=storeColor, bit1=storeDepth)
uniform vec2 uStoreScale;
void main()
{
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uTarget2.y || p.y >= uTarget2.z)
        return;
    uint flags = uTarget2.w;
    if ((flags & 1u) != 0u)
    {
        ivec2 szC = textureSize(uTexColor, 0);
        ivec2 spC = clamp(ivec2(floor((vec2(p) + 0.5) * uStoreScale)), ivec2(0), szC - ivec2(1));
        vec4 c = texelFetch(uTexColor, spC, 0);
        uvec4 cb = uvec4(clamp(floor(c * 255.0 + 0.5), 0.0, 255.0));
        uint rawC = cb.r | (cb.g << 8) | (cb.b << 16) | (cb.a << 24);
        writePx(uTarget.y, uTarget.x, uTarget.z, p.x, p.y, rawC);
    }
    if ((flags & 2u) != 0u)
    {
        ivec2 szD = textureSize(uTexDepth, 0);
        ivec2 spD = clamp(ivec2(floor((vec2(p) + 0.5) * uStoreScale)), ivec2(0), szD - ivec2(1));
        float d = texelFetch(uTexDepth, spD, 0).r;
        uint rawZ;
        if (uTarget2.x == 0x31u)
            rawZ = min(uint(floor(clamp(d, 0.0, 1.0) * 16777216.0 + 0.5)), 0xFFFFFFu);
        else
            rawZ = uint(min(floor(clamp(double(d), 0.0lf, 1.0lf) * 4294967296.0lf + 0.5lf), 4294967295.0lf));
        writePx(uTarget2.x, uTarget.w, uTarget.z, p.x, p.y, rawZ);
    }
}
)GLSL";

    static const char kCopyRtTexCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0) uniform sampler2D uSrcRt;
layout(rgba8, binding = 0) writeonly uniform image2D uOutTex;
uniform uvec4 uCopy;       // texW, texH, tpsm, texa
uniform vec2 uCopyScale;
uniform uvec4 uCopyRegion; // dx0, dy0, dx1, dy1 (exclusive)
void main()
{
    uvec2 p = uCopyRegion.xy + gl_GlobalInvocationID.xy;
    if (p.x >= uCopyRegion.z || p.y >= uCopyRegion.w)
        return;
    ivec2 szR = textureSize(uSrcRt, 0);
    ivec2 spR = clamp(ivec2(floor((vec2(p) + 0.5) * uCopyScale)), ivec2(0), szR - ivec2(1));
    vec4 c = texelFetch(uSrcRt, spR, 0);
    if (uCopy.z == 0x01u) // CT24: apply TEXA to alpha channel
    {
        uvec3 rgb = uvec3(clamp(floor(c.rgb * 255.0 + 0.5), 0.0, 255.0));
        bool rgbZero = (rgb.r == 0u && rgb.g == 0u && rgb.b == 0u);
        uint ta0 = uCopy.w & 0xFFu;
        uint aem = (uCopy.w >> 8) & 1u;
        uint a = (aem != 0u && rgbZero) ? 0u : ta0;
        c.a = float(a) / 255.0;
    }
    imageStore(uOutTex, ivec2(p), c);
}
)GLSL";

    // haven-local (#20 stage 2): Haven's shadow buffer pass 4 natively at render scale.
    // The game draws CT16 sprites over its CT32 shadow buffer (fbmsk 0x7FFFFFFF, texture = the same buffer as CT16,
    // dest x = src x + 8). In GS memory the CT16 pixels (x, y) and (x + 8, y) are the low / high halves of one CT32
    // word, so each sprite sets alpha bit 7 of a CT32 pixel from its green bit 7 (through TEXA). This applies exactly
    // that to every scaled pixel whose CT32 word lies inside the strip, using a page-local CT32 -> CT16 table.
    static const char kShadowA7CsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba8, binding = 0) uniform image2D uSurf;
layout(std430, binding = 9) readonly buffer HShadowTab { uint shTab[]; };
uniform uvec4 uShRect;   // CT16 strip rect x0, y0, x1, y1 (exclusive)
uniform uvec4 uShRegion; // scaled pixel region x0, y0, x1, y1 (exclusive)
uniform vec2 uShScale;   // 1x pixels per scaled pixel
uniform uvec4 uShTexa;   // ta0, ta1, aem, tfx | (vertex alpha << 8)
void main()
{
    uvec2 sp = uShRegion.xy + gl_GlobalInvocationID.xy;
    if (sp.x >= uShRegion.z || sp.y >= uShRegion.w)
        return;
    uvec2 p1 = uvec2(floor((vec2(sp) + 0.5) * uShScale));
    uint e = shTab[(p1.y & 31u) * 64u + (p1.x & 63u)];
    uvec2 g16 = uvec2((p1.x >> 6u) * 64u + (e & 0xFFu), (p1.y >> 5u) * 64u + (e >> 8u));
    if (g16.x < uShRect.x || g16.y < uShRect.y || g16.x >= uShRect.z || g16.y >= uShRect.w)
        return;
    vec4 c = imageLoad(uSurf, ivec2(sp));
    uint r = uint(clamp(floor(c.r * 255.0 + 0.5), 0.0, 255.0));
    uint g = uint(clamp(floor(c.g * 255.0 + 0.5), 0.0, 255.0));
    uint a = uint(clamp(floor(c.a * 255.0 + 0.5), 0.0, 255.0));
    uint lo = r | (g << 8u); // the low CT16 half: R5G5B5A1, A = green bit 7
    uint ta = ((lo & 0x8000u) != 0u) ? uShTexa.y : ((uShTexa.z != 0u && (lo & 0x7FFFu) == 0u) ? 0u : uShTexa.x);
    uint tfx = uShTexa.w & 0xFFu;
    uint va = uShTexa.w >> 8u;
    uint ao = (tfx == 1u) ? ta : min(255u, (ta * va) >> 7u);
    a = (a & 0x7Fu) | (ao & 0x80u);
    c.a = float(a) / 255.0;
    imageStore(uSurf, ivec2(sp), c);
}
)GLSL";

    // haven-local (#20 stage 2): Haven's shadow pass 3 (CT32 sprites, colour 0, fbmsk 0x7F808080): alpha bit 7 := 0
    // and, without blending, the low 7 bits of R, G, B := 0 (bit 7 of each kept) - on the scaled surface.
    static const char kShadowAClrCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba8, binding = 0) uniform image2D uSurf;
uniform uvec4 uShRegion; // scaled pixel region x0, y0, x1, y1 (exclusive)
uniform uint uShClrRgb;  // 1 = R, G, B &= 0x80 as well
void main()
{
    uvec2 sp = uShRegion.xy + gl_GlobalInvocationID.xy;
    if (sp.x >= uShRegion.z || sp.y >= uShRegion.w)
        return;
    vec4 c = imageLoad(uSurf, ivec2(sp));
    uvec4 b = uvec4(clamp(floor(c * 255.0 + 0.5), 0.0, 255.0));
    b.a &= 0x7Fu;
    if (uShClrRgb != 0u)
        b.rgb &= uvec3(0x80u);
    imageStore(uSurf, ivec2(sp), vec4(b) / 255.0);
}
)GLSL";

    // haven-local (Bug 3 / new_rec_2): copy a rect from a scaled Z24 DepthSurface into a scaled CT32 ColorSurface.
    // uFlags bit 0 = swizzleDst (Z32 <- Z24: [2285]), bit 1 = swizzleSrc (CT32 <- CT24 reading Z24: [2787]).
    static const char kLightZCopyCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0) uniform sampler2D uSrcDepth;
layout(rgba8, binding = 0) writeonly uniform image2D uDstColor;
uniform uvec4 uDstRegion; // scaled dst x0, y0, x1, y1 (exclusive)
uniform vec4 uSrcRect;    // scaled src x0, y0, x1, y1
uniform uvec4 uSurfSizes; // ps2W, ps2H, scW, scH
uniform uint uAlphaByte;  // bits0..7=alphaByte, bit8=swizzleDst, bit9=swizzleSrc

ivec2 z32ToCt32(ivec2 sp, uvec2 ps2Sz, uvec2 scSz)
{
    if (ps2Sz == scSz)
        return ivec2(sp.x ^ 32, sp.y ^ 16);
    vec2 p = (vec2(sp) + 0.5) * vec2(ps2Sz) / vec2(scSz);
    ivec2 ip = ivec2(floor(p));
    vec2 fp = p - vec2(ip);
    ivec2 sw = ivec2(ip.x ^ 32, ip.y ^ 16);
    ivec2 outP = ivec2(floor((vec2(sw) + fp) * vec2(scSz) / vec2(ps2Sz)));
    return clamp(outP, ivec2(0), ivec2(scSz) - ivec2(1));
}

void main()
{
    uvec2 sp = uDstRegion.xy + gl_GlobalInvocationID.xy;
    if (sp.x >= uDstRegion.z || sp.y >= uDstRegion.w)
        return;
    vec2 t = (vec2(sp) - vec2(uDstRegion.xy) + 0.5) / max(vec2(uDstRegion.zw - uDstRegion.xy), vec2(1.0));
    vec2 srcPos = mix(uSrcRect.xy, uSrcRect.zw, t);
    ivec2 srcSz = textureSize(uSrcDepth, 0);
    ivec2 srcI = clamp(ivec2(floor(srcPos)), ivec2(0), srcSz - ivec2(1));
    if ((uAlphaByte & 512u) != 0u)
        srcI = z32ToCt32(srcI, uSurfSizes.xy, uvec2(srcSz));
    float d = texelFetch(uSrcDepth, srcI, 0).r;
    uint z24 = min(uint(clamp(d, 0.0, 1.0) * 16777216.0 + 0.5), 0xFFFFFFu);
    uvec4 rgba = uvec4(z24 & 0xFFu, (z24 >> 8) & 0xFFu, (z24 >> 16) & 0xFFu, uAlphaByte & 0xFFu);
    ivec2 dstC = ((uAlphaByte & 256u) != 0u) ? z32ToCt32(ivec2(sp), uSurfSizes.xy, uSurfSizes.zw) : ivec2(sp);
    imageStore(uDstColor, dstC, vec4(rgba) / 255.0);
}
)GLSL";

    // haven-local (Bug 3): batched single-bit / masked Z-tested sprite passes on a shared fbp == zbp scaled CT32 surface
    // (Haven's cave torch/pickup light-mask bit-plane extraction on fbp=275).
    static const char kLightMaskBitCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(rgba8, binding = 0) uniform image2D uSurf;
uniform uvec4 uRegion;    // scaled x0, y0, x1, y1 (exclusive)
uniform uvec4 uSurfSizes; // ps2W, ps2H, scW, scH
uniform uint uPassCount;  // 1..32
uniform uint uPasses[128]; // 4 uints per pass: spriteRgba, effectiveFbmsk, spriteZ, flags(b0=fbIsZ,b1=zIsZ,b2=zIs24,b3..4=ztst)

ivec2 z32ToCt32(ivec2 sp, uvec2 ps2Sz, uvec2 scSz)
{
    if (ps2Sz == scSz)
        return ivec2(sp.x ^ 32, sp.y ^ 16);
    vec2 p = (vec2(sp) + 0.5) * vec2(ps2Sz) / vec2(scSz);
    ivec2 ip = ivec2(floor(p));
    vec2 fp = p - vec2(ip);
    ivec2 sw = ivec2(ip.x ^ 32, ip.y ^ 16);
    ivec2 outP = ivec2(floor((vec2(sw) + fp) * vec2(scSz) / vec2(ps2Sz)));
    return clamp(outP, ivec2(0), ivec2(scSz) - ivec2(1));
}

void main()
{
    uvec2 sp = uRegion.xy + gl_GlobalInvocationID.xy;
    if (sp.x >= uRegion.z || sp.y >= uRegion.w)
        return;
    ivec2 p0 = ivec2(sp);
    ivec2 p1 = z32ToCt32(p0, uSurfSizes.xy, uSurfSizes.zw);
    bool p1InRegion = (p1.x >= int(uRegion.x) && p1.x < int(uRegion.z) &&
                       p1.y >= int(uRegion.y) && p1.y < int(uRegion.w));
    if (p1InRegion)
    {
        // Canonical half of the (p0, p1) involution pair handles both pixels in registers -> 0 races!
        if (p0.x > p1.x || (p0.x == p1.x && p0.y > p1.y))
            return;
    }

    uvec4 b0 = uvec4(clamp(floor(imageLoad(uSurf, p0) * 255.0 + 0.5), 0.0, 255.0));
    uint w0 = b0.r | (b0.g << 8) | (b0.b << 16) | (b0.a << 24);
    uint origW0 = w0;

    uvec4 b1 = uvec4(clamp(floor(imageLoad(uSurf, p1) * 255.0 + 0.5), 0.0, 255.0));
    uint w1 = b1.r | (b1.g << 8) | (b1.b << 16) | (b1.a << 24);
    uint origW1 = w1;

    for (uint i = 0u; i < uPassCount; ++i)
    {
        uint base   = i * 4u;
        uint spRgba = uPasses[base + 0u];
        uint effMsk = uPasses[base + 1u];
        uint spZ    = uPasses[base + 2u];
        uint flags  = uPasses[base + 3u];
        uint ztst   = (flags >> 3) & 3u;
        if (ztst == 0u)
            continue;
        bool fbIsZ = (flags & 1u) != 0u;
        bool zIsZ  = (flags & 2u) != 0u;
        bool zIs24 = (flags & 4u) != 0u;

        uint prevW0 = w0;
        uint prevW1 = w1;

        // Pixel p0: Z at (zIsZ ? p1 : p0), FB at (fbIsZ ? p1 : p0)
        bool pass0 = true;
        if (ztst != 1u)
        {
            uint zw0 = zIsZ ? prevW1 : prevW0;
            uint storedZ0 = zIs24 ? (zw0 & 0x00FFFFFFu) : zw0;
            pass0 = (ztst == 2u) ? (spZ >= storedZ0) : (spZ > storedZ0);
        }
        // Pixel p1 (if in region): Z at (zIsZ ? p0 : p1), FB at (fbIsZ ? p0 : p1)
        bool pass1 = false;
        if (p1InRegion)
        {
            pass1 = true;
            if (ztst != 1u)
            {
                uint zw1 = zIsZ ? prevW0 : prevW1;
                uint storedZ1 = zIs24 ? (zw1 & 0x00FFFFFFu) : zw1;
                pass1 = (ztst == 2u) ? (spZ >= storedZ1) : (spZ > storedZ1);
            }
        }

        if (pass0)
        {
            if (fbIsZ) w1 = (spRgba & ~effMsk) | (w1 & effMsk);
            else       w0 = (spRgba & ~effMsk) | (w0 & effMsk);
        }
        if (pass1)
        {
            if (fbIsZ) w0 = (spRgba & ~effMsk) | (w0 & effMsk);
            else       w1 = (spRgba & ~effMsk) | (w1 & effMsk);
        }
    }

    if (w0 != origW0)
    {
        uvec4 ob0 = uvec4(w0 & 0xFFu, (w0 >> 8) & 0xFFu, (w0 >> 16) & 0xFFu, (w0 >> 24) & 0xFFu);
        imageStore(uSurf, p0, vec4(ob0) / 255.0);
    }
    if (w1 != origW1)
    {
        uvec4 ob1 = uvec4(w1 & 0xFFu, (w1 >> 8) & 0xFFu, (w1 >> 16) & 0xFFu, (w1 >> 24) & 0xFFu);
        imageStore(uSurf, p1, vec4(ob1) / 255.0);
    }
}
)GLSL";

    // haven-local (#20 stage 2): T8H texture read straight from a scaled CT32 render target (index = alpha byte),
    // through the CLUT - Haven's shadow composite and haze passes, without a 1x bufVram round-trip.
    static const char kRttPalCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(binding = 0) uniform sampler2D uSrcRt;
layout(rgba8, binding = 0) writeonly uniform image2D uOutTex;
layout(std430, binding = 3) readonly buffer HClut { uint clut[]; };
uniform uvec4 uPalA;      // texW, texH, texa, clutSlot
uniform uvec4 uPalB;      // cpsm, csm, csa, tpsm
uniform uvec4 uPalRegion; // dx0, dy0, dx1, dy1 (exclusive)

uint applyTexa(uint texa, uint psm, uint texel)
{
    if (psm == 0x00u)
        return texel;
    uint r = texel & 0xFFu, g = (texel >> 8) & 0xFFu, b = (texel >> 16) & 0xFFu;
    bool rgbZero = r == 0u && g == 0u && b == 0u;
    uint a = (texel >> 24) & 0xFFu;
    uint ta0 = texa & 0xFFu, aem = (texa >> 8) & 1u, ta1 = (texa >> 16) & 0xFFu;
    if (psm == 0x01u)
        a = (aem != 0u && rgbZero) ? 0u : ta0;
    else if (psm == 0x02u || psm == 0x0Au)
        a = (a & 0x80u) != 0u ? ta1 : ((aem != 0u && rgbZero) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

uint lookupClut8(uint cpsm, uint csm, uint csa, uint clutSlot, uint texa, uint index)
{
    bool sixteen = cpsm == 0x02u || cpsm == 0x0Au;
    uint csaMask = sixteen ? 0x1Fu : 0x0Fu;
    uint clutBase = (csa & csaMask) << 4;
    uint ci = (clutBase + index) & (sixteen ? 0x1FFu : 0x0FFu);
    if (!sixteen && csm == 0u)
    {
        uint block = min((index & 0xF0u) + clutBase, 240u);
        ci = block + (index & 0x0Fu);
    }
    uint base = clutSlot * 512u;
    if (cpsm == 0x00u)
        return applyTexa(texa, 0x00u, (clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16));
    if (cpsm == 0x01u)
        return applyTexa(texa, 0x01u, ((clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16)) & 0x00FFFFFFu);
    if (sixteen)
        return applyTexa(texa, cpsm, rgba5551to8888(clut[base + ci] & 0xFFFFu));
    return 0xFFFF00FFu;
}

void main()
{
    uvec2 p = uPalRegion.xy + gl_GlobalInvocationID.xy;
    if (p.x >= uPalRegion.z || p.y >= uPalRegion.w)
        return;
    ivec2 szR = textureSize(uSrcRt, 0);
    ivec2 spR = clamp(ivec2(p), ivec2(0), szR - ivec2(1));
    vec4 src = texelFetch(uSrcRt, spR, 0);
    uint idx = uint(clamp(floor(src.a * 255.0 + 0.5), 0.0, 255.0));
    uint c = lookupClut8(uPalB.x, uPalB.y, uPalB.z, uPalA.w, uPalA.z, idx);
    vec4 rgba = vec4(float(c & 0xFFu), float((c >> 8) & 0xFFu), float((c >> 16) & 0xFFu), float(c >> 24)) / 255.0;
    imageStore(uOutTex, ivec2(p), rgba);
}
)GLSL";

    static const char kDecodeTexCsBody[] = R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 3) readonly buffer HClut { uint clut[]; };
layout(rgba8, binding = 0) writeonly uniform image2D uOutTex;
uniform uvec4 uTexA; // tbp0, tbw, tpsm, texW
uniform uvec4 uTexB; // texH, texa, cpsm, csm
uniform uvec4 uTexC; // csa, clutSlot, 0, 0

uint applyTexa(uint texa, uint psm, uint texel)
{
    if (psm == 0x00u)
        return texel;
    uint r = texel & 0xFFu, g = (texel >> 8) & 0xFFu, b = (texel >> 16) & 0xFFu;
    bool rgbZero = r == 0u && g == 0u && b == 0u;
    uint a = (texel >> 24) & 0xFFu;
    uint ta0 = texa & 0xFFu, aem = (texa >> 8) & 1u, ta1 = (texa >> 16) & 0xFFu;
    if (psm == 0x01u)
        a = (aem != 0u && rgbZero) ? 0u : ta0;
    else if (psm == 0x02u || psm == 0x0Au)
        a = (a & 0x80u) != 0u ? ta1 : ((aem != 0u && rgbZero) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

bool isFourBit(uint psm) { return psm == 0x14u || psm == 0x24u || psm == 0x2Cu; }
bool isEightBit(uint psm) { return psm == 0x13u || psm == 0x1Bu; }

uint lookupClut(uint tpsm, uint cpsm, uint csm, uint csa, uint clutSlot, uint texa, uint index)
{
    bool sixteen = cpsm == 0x02u || cpsm == 0x0Au;
    uint csaMask = sixteen ? 0x1Fu : 0x0Fu;
    uint clutBase = (csa & csaMask) << 4;
    uint srcIdx = isFourBit(tpsm) ? (index & 0x0Fu) : index;
    uint ci = (clutBase + srcIdx) & (sixteen ? 0x1FFu : 0x0FFu);
    if (!sixteen && csm == 0u && isEightBit(tpsm))
    {
        uint block = min((srcIdx & 0xF0u) + clutBase, 240u);
        ci = block + (srcIdx & 0x0Fu);
    }
    uint base = clutSlot * 512u;
    if (cpsm == 0x00u)
        return applyTexa(texa, 0x00u, (clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16));
    if (cpsm == 0x01u)
        return applyTexa(texa, 0x01u, ((clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16)) & 0x00FFFFFFu);
    if (sixteen)
        return applyTexa(texa, cpsm, rgba5551to8888(clut[base + ci] & 0xFFFFu));
    return 0xFFFF00FFu;
}

void main()
{
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uTexA.w || p.y >= uTexB.x)
        return;
    uint tpsm = uTexA.z;
    uint raw = readPx(tpsm, uTexA.x, uTexA.y, p.x, p.y);
    uint c;
    if (isFourBit(tpsm) || isEightBit(tpsm))
        c = lookupClut(tpsm, uTexB.z, uTexB.w, uTexC.x, uTexC.y, uTexB.y, raw & 0xFFu);
    else if (tpsm == 0x00u || tpsm == 0x30u || tpsm == 0x01u || tpsm == 0x31u)
        c = applyTexa(uTexB.y, tpsm, raw);
    else if (tpsm == 0x02u || tpsm == 0x0Au || tpsm == 0x32u || tpsm == 0x3Au)
        c = applyTexa(uTexB.y, tpsm, rgba5551to8888(raw));
    else
        c = 0xFFFF00FFu;
    vec4 rgba = vec4(float(c & 0xFFu), float((c >> 8) & 0xFFu), float((c >> 16) & 0xFFu), float(c >> 24)) / 255.0;
    imageStore(uOutTex, ivec2(p), rgba);
}
)GLSL";

    static const char kDateStencilFs[] = R"GLSL(#version 430
layout(binding = 0) uniform sampler2D uTexColor;
void main()
{
    float a = texelFetch(uTexColor, ivec2(gl_FragCoord.xy), 0).a;
    uint aByte = uint(clamp(floor(a * 255.0 + 0.5), 0.0, 255.0));
    if ((aByte & 0x80u) == 0u)
        discard;
}
)GLSL";

    static const char kSeedMsaaDepthFs[] = R"GLSL(#version 430
layout(binding = 0) uniform sampler2D uDepth;
void main()
{
    gl_FragDepth = texelFetch(uDepth, ivec2(gl_FragCoord.xy), 0).r;
}
)GLSL";

    static const char kResolveMsaaDepthFs[] = R"GLSL(#version 430
layout(binding = 0) uniform sampler2DMS uDepthMs;
void main()
{
    gl_FragDepth = texelFetch(uDepthMs, ivec2(gl_FragCoord.xy), 0).r;
}
)GLSL";

    static const char kDrawVs[] = R"GLSL(#version 430
layout(location = 0) in vec2 aPos;
layout(location = 1) in float aZ;
layout(location = 2) in vec3 aStq;
layout(location = 3) in vec4 aCol;
layout(location = 4) in vec4 aFog;
uniform vec2 uInvFbSize; // (2.0 / fbW, 2.0 / fbH)
out vec3 vStq;
out vec4 vCol;
out float vFog;
void main()
{
    gl_Position = vec4(aPos * uInvFbSize - 1.0, aZ * 2.0 - 1.0, 1.0);
    vStq = aStq;
    vCol = aCol;
    vFog = aFog.x;
}
)GLSL";

    static const char kDrawFs[] = R"GLSL(#version 430
in vec3 vStq;
in vec4 vCol;
in float vFog;
layout(binding = 0) uniform sampler2D uTex;
layout(binding = 1) uniform sampler2D uDstCopy;
// uMode.w: bits0..1=blendMode, bit2=fba, bits3..4=wrapU, bits5..6=wrapV, bit7=linear, bits8..16=blendFix, bit17=fge, bit18=dstAlphaBlend
uniform uvec4 uMode;  // x: tme, y: tfx, z: tcc, w: packed flags
uniform uvec4 uAlpha; // x: ate, y: atst, z: aref, w: passMode (0=normal/discard on fail, 1=keep pass, 2=keep fail)
uniform uvec4 uClamp; // x: minU, y: maxU, z: minV, w: maxV (used when wrapU >= 2 || wrapV >= 2)
uniform vec4 uFogCol;
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oBlend;

bool passAlpha(uint atst, uint aref, uint a)
{
    switch (atst)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return a < aref;
    case 3u: return a <= aref;
    case 4u: return a == aref;
    case 5u: return a >= aref;
    case 6u: return a > aref;
    default: return a != aref;
    }
}

int wrapCoord(int c, int sz, uint mode, uint rmin, uint rmax)
{
    if (mode == 0u) return int(uint(c) & uint(sz - 1));
    if (mode == 1u) return clamp(c, 0, sz - 1);
    if (mode == 2u) return min(max(c, int(rmin)), int(rmax));
    return int((uint(c) & rmin) | rmax);
}

void main()
{
    vec4 c = vCol;
    uint wrapU = (uMode.w >> 3) & 3u;
    uint wrapV = (uMode.w >> 5) & 3u;
    uint isLin = (uMode.w >> 7) & 1u;
    if (uMode.x != 0u)
    {
        float q = abs(vStq.z) > 1.0e-8 ? vStq.z : 1.0;
        vec2 uv = vStq.xy / q;
        vec4 t;
        if (wrapU <= 1u && wrapV <= 1u)
        {
            t = texture(uTex, uv);
        }
        else
        {
            ivec2 ts = textureSize(uTex, 0);
            if (isLin == 0u)
            {
                int ix = wrapCoord(int(floor(uv.x * float(ts.x))), ts.x, wrapU, uClamp.x, uClamp.y);
                int iy = wrapCoord(int(floor(uv.y * float(ts.y))), ts.y, wrapV, uClamp.z, uClamp.w);
                t = texelFetch(uTex, ivec2(ix, iy), 0);
            }
            else
            {
                vec2 tc = uv * vec2(ts) - 0.5;
                ivec2 i0 = ivec2(floor(tc));
                vec2 f = fract(tc);
                int x0 = wrapCoord(i0.x,     ts.x, wrapU, uClamp.x, uClamp.y);
                int x1 = wrapCoord(i0.x + 1, ts.x, wrapU, uClamp.x, uClamp.y);
                int y0 = wrapCoord(i0.y,     ts.y, wrapV, uClamp.z, uClamp.w);
                int y1 = wrapCoord(i0.y + 1, ts.y, wrapV, uClamp.z, uClamp.w);
                vec4 t00 = texelFetch(uTex, ivec2(x0, y0), 0);
                vec4 t10 = texelFetch(uTex, ivec2(x1, y0), 0);
                vec4 t01 = texelFetch(uTex, ivec2(x0, y1), 0);
                vec4 t11 = texelFetch(uTex, ivec2(x1, y1), 0);
                t = mix(mix(t00, t10, f.x), mix(t01, t11, f.x), f.y);
            }
        }
        if (uMode.y == 0u) // MODULATE: (t * c * 255) / 128
        {
            c.rgb = clamp(t.rgb * c.rgb * (255.0 / 128.0), 0.0, 1.0);
            if (uMode.z != 0u)
            {
                // haven-local: the GS works on whole alpha bytes and rounds DOWN: (At * Af) >> 7. Rounding to nearest
                // turned 127 * 129 / 128 into 128, which set the destination-alpha bit on planet land and made the
                // haze pass (DATE, DATM 0) skip whole pieces: dark land patches popping in from space.
                float ta = floor(t.a * 255.0 + 0.02);
                float fa = floor(c.a * 255.0 + 0.02);
                c.a = min(floor(ta * fa / 128.0 + 0.001), 255.0) / 255.0;
            }
        }
        else if (uMode.y == 1u) // DECAL
        {
            c.rgb = t.rgb;
            if (uMode.z != 0u)
                c.a = t.a;
        }
        else // HIGHLIGHT (2) / HIGHLIGHT2 (3)
        {
            c.rgb = clamp(t.rgb * c.rgb * (255.0 / 128.0) + c.a, 0.0, 1.0);
            if (uMode.z != 0u)
                c.a = (uMode.y == 2u) ? clamp(t.a + c.a, 0.0, 1.0) : t.a;
        }
    }
    if (((uMode.w >> 17) & 1u) != 0u)
    {
        float effFog = clamp(1.0 - (1.0 - vFog) * uFogCol.a, 0.0, 1.0);
        c.rgb = mix(uFogCol.rgb, c.rgb, effFog);
    }
    if (uAlpha.w == 3u)
    {
        uint aByte = uint(clamp(floor(c.a * 255.0 + 0.5), 0.0, 255.0));
        if (uAlpha.x != 0u && !passAlpha(uAlpha.y, uAlpha.z, aByte))
            discard;
        if ((aByte & 0x80u) != 0u)
            discard;
    }
    else if (uAlpha.x != 0u)
    {
        uint aByte = uint(clamp(floor(c.a * 255.0 + 0.5), 0.0, 255.0));
        bool ok = passAlpha(uAlpha.y, uAlpha.z, aByte);
        if (uAlpha.w <= 1u)
        {
            if (!ok) discard;
        }
        else
        {
            if (ok) discard;
        }
    }
    uint bMode = uMode.w & 3u;
    uint fba = (uMode.w >> 2) & 1u;
    uint bFix = (uMode.w >> 8) & 0x1FFu;
    float factor = (bFix != 0u) ? (float(bFix - 1u) / 128.0) : (c.a * (255.0 / 128.0));
    float outA = c.a;
    if (fba != 0u)
    {
        uint aByte = uint(clamp(floor(c.a * 255.0 + 0.5), 0.0, 255.0));
        outA = float(aByte | 0x80u) / 255.0;
    }
    if (((uMode.w >> 18) & 1u) != 0u)
    {
        // Exact PS2 ALPHA blend via dst snapshot (all csel==1 Ad modes + any non-HW mode)
        vec4 dst = texelFetch(uDstCopy, ivec2(gl_FragCoord.xy), 0);
        uint ar = (uMode.w >> 19) & 0xFFu;
        uint asel = ar & 3u, bsel = (ar >> 2) & 3u, csel = (ar >> 4) & 3u, dsel = (ar >> 6) & 3u;
        vec3 A = (asel == 0u) ? c.rgb : ((asel == 1u) ? dst.rgb : vec3(0.0));
        vec3 B = (bsel == 0u) ? c.rgb : ((bsel == 1u) ? dst.rgb : vec3(0.0));
        vec3 D = (dsel == 0u) ? c.rgb : ((dsel == 1u) ? dst.rgb : vec3(0.0));
        float C = (csel == 1u) ? (dst.a * (255.0 / 128.0)) : factor;
        oColor = vec4(clamp((A - B) * C + D, 0.0, 1.0), outA);
        oBlend = vec4(0.0, 0.0, 0.0, 1.0);
    }
    else
    {
        uint bOp = (uMode.w >> 19) & 7u;
        if (bOp == 1u)
            oColor = vec4(clamp(c.rgb * factor, 0.0, 1.0), outA);
        else if (bOp == 2u)
            oColor = vec4(clamp(c.rgb * (1.0 + factor), 0.0, 1.0), outA);
        else if (bOp == 3u)
            oColor = vec4(clamp(c.rgb * max(1.0 - factor, 0.0), 0.0, 1.0), outA);
        else if (bOp == 4u)
            oColor = vec4(0.0, 0.0, 0.0, outA);
        else
            oColor = vec4(c.rgb, outA);
        oBlend = vec4(0.0, 0.0, 0.0, clamp(factor, 0.0, 1.0));
    }
}
)GLSL";
}

struct HavenNativeGl
{
    bool ready = false;
    bool enabled = false;
    bool vramFree = false;

    GLuint progLoad = 0, progStore = 0, progDecodeTex = 0, progCopyRtTex = 0, progDraw = 0, progDateStencil = 0;
    GLuint progSeedMsaaDepth = 0, progResolveMsaaDepth = 0;
    GLint uLoadTarget = -1, uLoadTarget2 = -1, uLoadScaleInv = -1;
    GLint uStoreTarget = -1, uStoreTarget2 = -1, uStoreScale = -1;
    GLint uDecA = -1, uDecB = -1, uDecC = -1;
    GLint uCopyRt = -1, uCopyScale = -1, uCopyRegion = -1;
    // haven-local (#20 stage 2): native shadow buffer (pass 4 alpha-bit copy) + T8H render-target palette reads
    GLuint progShadowA7 = 0, progRttPal = 0, bufShadowTab = 0, progShadowAClr = 0;
    GLint uClrRegion = -1, uClrRgb = -1;
    GLint uShRect = -1, uShRegion = -1, uShScale = -1, uShTexa = -1, uPalA = -1, uPalB = -1, uPalRegion = -1;
    bool shadowA7Ok = false;
    // haven-local (Bug 3): native scaled cave light-mask passes on fbp=275 (Z24->Z32 swizzled copy + batched bit-plane sprites)
    GLuint progLightZCopy = 0, progLightMaskBit = 0;
    GLint uLzDstRegion = -1, uLzSrcRect = -1, uLzSurfSizes = -1, uLzAlphaByte = -1;
    GLint uLmRegion = -1, uLmSurfSizes = -1, uLmPassCount = -1, uLmPasses = -1;
    bool lightMaskOk = false;
    static constexpr uint32_t kMaxLmBatch = 32u;
    uint32_t lmBatchCount = 0;
    uint32_t lmBatchFbp = 0, lmBatchFbw = 0;
    uint32_t lmBatchSx0 = 0, lmBatchSy0 = 0, lmBatchSx1 = 0, lmBatchSy1 = 0;
    bool lmBatchFbIsZ = false;
    uint32_t lmBatchData[kMaxLmBatch * 4u]{};
    // Pending single-pass accumulator that merges consecutive horizontally-adjacent PS2 column strips
    // (sent as separate SubmitNativeStrip calls) before committing the unified rect into lmBatch.
    bool lmCurActive = false;
    uint32_t lmCurFbp = 0, lmCurFbw = 0;
    uint32_t lmCurSx0 = 0, lmCurSy0 = 0, lmCurSx1 = 0, lmCurSy1 = 0;
    uint32_t lmCurRgba = 0, lmCurFbmsk = 0, lmCurSpZ = 0, lmCurFlags = 0;
    GLint uDrawInvFb = -1, uDrawMode = -1, uDrawAlpha = -1, uDrawClamp = -1, uDrawFog = -1;

    GLuint fbo = 0, fboStencil = 0, texColor = 0, texDepth = 0;
    GLuint msaaFbo = 0, msaaColorRb = 0, msaaDepthTex = 0;
    uint32_t msaaW = 0, msaaH = 0;
    int msaaSamplesAlloc = 0;
    GLuint dstSnapTex = 0, dstSnapFbo = 0;
    uint32_t dstSnapW = 0, dstSnapH = 0;
    void ensureDstSnap(HavenGL &gl, uint32_t w, uint32_t h)
    {
        if (dstSnapTex && dstSnapW == w && dstSnapH == h)
            return;
        if (dstSnapFbo) { gl.DeleteFramebuffers(1, &dstSnapFbo); dstSnapFbo = 0; }
        if (dstSnapTex) { gl.DeleteTextures(1, &dstSnapTex); dstSnapTex = 0; }
        gl.GenTextures(1, &dstSnapTex);
        gl.BindTexture(HGL_TEXTURE_2D, dstSnapTex);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
        gl.BindTexture(HGL_TEXTURE_2D, 0);
        gl.GenFramebuffers(1, &dstSnapFbo);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, dstSnapFbo);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, dstSnapTex, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        dstSnapW = w; dstSnapH = h;
    }
    int maxMsaaSupported = 1;
    int maxAnisoSupported = 1;
    bool mipStorageOn = false;
    float curResScale = 1.0f;   // vertical internal scale (and horizontal at 4:3)
    float curResScaleX = 1.0f;  // horizontal internal scale = curResScale * widescreen factor (Item #15)
    std::unordered_set<GLuint> mipsValid;

    static uint32_t scaleDim(uint32_t d, float sc)
    {
        if (std::fabs(sc - 1.0f) < 0.001f)
            return std::max(1u, d);
        return std::clamp<uint32_t>(static_cast<uint32_t>(std::lround(static_cast<double>(d) * sc)), 1u, 16384u); // Item #15: ultrawide 4K needs > 4096
    }

    static GLsizei calcMipLevels(uint32_t w, uint32_t h)
    {
        uint32_t m = std::max(w, h);
        GLsizei lv = 1;
        while (m > 1u) { m >>= 1u; ++lv; }
        return lv;
    }

    bool ensureMsaaTarget(HavenGL &gl, uint32_t w, uint32_t h, int samples)
    {
        if (msaaFbo && msaaW == w && msaaH == h && msaaSamplesAlloc == samples)
            return true;
        if (msaaFbo) { gl.DeleteFramebuffers(1, &msaaFbo); msaaFbo = 0; }
        if (dstSnapFbo) { gl.DeleteFramebuffers(1, &dstSnapFbo); dstSnapFbo = 0; }
        if (dstSnapTex) { gl.DeleteTextures(1, &dstSnapTex); dstSnapTex = 0; }
        dstSnapW = dstSnapH = 0;
        if (msaaColorRb) { gl.DeleteRenderbuffers(1, &msaaColorRb); msaaColorRb = 0; }
        if (msaaDepthTex) { gl.DeleteTextures(1, &msaaDepthTex); msaaDepthTex = 0; }
        gl.GenFramebuffers(1, &msaaFbo);
        gl.GenRenderbuffers(1, &msaaColorRb);
        gl.BindRenderbuffer(HGL_RENDERBUFFER, msaaColorRb);
        gl.RenderbufferStorageMultisample(HGL_RENDERBUFFER, samples, HGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        gl.BindRenderbuffer(HGL_RENDERBUFFER, 0);
        gl.GenTextures(1, &msaaDepthTex);
        gl.BindTexture(HGL_TEXTURE_2D_MULTISAMPLE, msaaDepthTex);
        gl.TexStorage2DMultisample(HGL_TEXTURE_2D_MULTISAMPLE, samples, HGL_DEPTH32F_STENCIL8,
                                   static_cast<GLsizei>(w), static_cast<GLsizei>(h), HGL_TRUE);
        gl.BindTexture(HGL_TEXTURE_2D_MULTISAMPLE, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, msaaFbo);
        gl.FramebufferRenderbuffer(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_RENDERBUFFER, msaaColorRb);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_DEPTH_STENCIL_ATTACHMENT, HGL_TEXTURE_2D_MULTISAMPLE, msaaDepthTex, 0);
        const bool ok = (gl.CheckFramebufferStatus(HGL_FRAMEBUFFER) == HGL_FRAMEBUFFER_COMPLETE);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        if (!ok)
        {
            gl.DeleteFramebuffers(1, &msaaFbo); msaaFbo = 0;
            gl.DeleteRenderbuffers(1, &msaaColorRb); msaaColorRb = 0;
            gl.DeleteTextures(1, &msaaDepthTex); msaaDepthTex = 0;
            msaaW = msaaH = 0; msaaSamplesAlloc = 0;
            return false;
        }
        msaaW = w; msaaH = h; msaaSamplesAlloc = samples;
        return true;
    }
    uint32_t fboW = 0, fboH = 0;
    GLuint vaoEmpty = 0, vaoDraw = 0, vboDraw = 0;
    size_t capVbo = 0;

    // Persistent GPU-resident render targets (PS2X_VRAM_FREE=1, default)
    struct ColorSurface
    {
        uint32_t fbp = 0, fbw = 0;
        uint32_t w = 0, h = 0;
        uint32_t scaledW = 0, scaledH = 0;
        uint32_t pageFirst = 0, pageCount = 0;
        GLuint texColor = 0;
        bool gpuValid = false;
        bool vramDirty = false;
        bool alphaWritten = false; // false = CT24-only writes; store back as CT24 to preserve VRAM top byte
        uint64_t surfaceGen = 1ull;
        uint64_t lastUsed = 0ull;
        // haven-local (Bug 4b): dedicated in-place RTT/palette copies per ColorSurface (zero per-frame alloc/delete churn)
        GLuint texRttCopy = 0;
        uint32_t rttCopyW = 0, rttCopyH = 0;
        uint64_t rttCopyGen = 0ull;
        uint32_t rttCopyPsm = 0xFFu, rttCopyTexa = 0u;
        GLuint texPalCopy = 0;
        uint32_t palCopyW = 0, palCopyH = 0;
        uint64_t palCopyGen = 0ull, palCopyClutGen = 0ull;
        uint32_t palCopyClutMeta = 0u, palCopyTexa = 0u;
        // Dirty bounding boxes (scaled pixels) since last texPalCopy / texRttCopy update
        uint32_t palDirtyX0 = 0, palDirtyY0 = 0, palDirtyX1 = 0, palDirtyY1 = 0;
        uint32_t palValidX0 = 0, palValidY0 = 0, palValidX1 = 0, palValidY1 = 0;
        uint32_t rttDirtyX0 = 0, rttDirtyY0 = 0, rttDirtyX1 = 0, rttDirtyY1 = 0;
        uint64_t lastDepthKey = 0ull; // haven-local: depth surface paired with this color target (for SSRT)
        void markDirtyRect(uint32_t sx0, uint32_t sy0, uint32_t sx1, uint32_t sy1)
        {
            sx1 = std::min(sx1, scaledW);
            sy1 = std::min(sy1, scaledH);
            if (sx1 <= sx0 || sy1 <= sy0) return;
            if (palDirtyX1 <= palDirtyX0) { palDirtyX0 = sx0; palDirtyY0 = sy0; palDirtyX1 = sx1; palDirtyY1 = sy1; }
            else { palDirtyX0 = std::min(palDirtyX0, sx0); palDirtyY0 = std::min(palDirtyY0, sy0); palDirtyX1 = std::max(palDirtyX1, sx1); palDirtyY1 = std::max(palDirtyY1, sy1); }
            if (rttDirtyX1 <= rttDirtyX0) { rttDirtyX0 = sx0; rttDirtyY0 = sy0; rttDirtyX1 = sx1; rttDirtyY1 = sy1; }
            else { rttDirtyX0 = std::min(rttDirtyX0, sx0); rttDirtyY0 = std::min(rttDirtyY0, sy0); rttDirtyX1 = std::max(rttDirtyX1, sx1); rttDirtyY1 = std::max(rttDirtyY1, sy1); }
        }
        void markAllDirty() { markDirtyRect(0u, 0u, scaledW, scaledH); }
        void invalidateGpu(bool clearDirty = false)
        {
            gpuValid = false;
            if (clearDirty)
            {
                vramDirty = false;
                alphaWritten = false;
            }
            rttCopyGen = 0ull;
            palCopyGen = 0ull;
            palValidX0 = palValidY0 = palValidX1 = palValidY1 = 0u;
            ++surfaceGen;
            markAllDirty();
        }
    };
    struct DepthSurface
    {
        uint32_t zbp = 0, fbw = 0, zpsm = 0;
        uint32_t w = 0, h = 0;
        uint32_t scaledW = 0, scaledH = 0;
        uint32_t pageFirst = 0, pageCount = 0;
        GLuint texDepth = 0;
        bool gpuValid = false;
        bool vramDirty = false;
        bool stencilValid = false;
        uint64_t lastUsed = 0ull;
    };
    std::unordered_map<uint64_t, ColorSurface> colorSurfaces;
    std::unordered_map<uint64_t, DepthSurface> depthSurfaces;
    std::unordered_map<uint64_t, GLuint> fboCache;        // (texColor << 32) | texDepth -> FBO
    std::unordered_map<GLuint, GLuint> fboStencilCache;   // texDepth -> stencil-only FBO
    ColorSurface *activeColor = nullptr;
    DepthSurface *activeDepth = nullptr;
    GLuint activeFbo = 0;
    GLuint activeFboStencil = 0;
    uint64_t surfaceClock = 0ull;

    // PC-side linear texture & CLUT upload store (bypasses bufVram swizzle/unswizzle on normal frames)
    struct PcUploadEntry
    {
        uint32_t dbp = 0, dbw = 0, dpsm = 0;
        uint32_t w = 0, h = 0;
        uint32_t pageFirst = 0, pageCount = 0;
        uint64_t contentKey = 0;
        uint64_t lastUsed = 0;
        std::vector<uint8_t> rawBytes;
    };
    std::unordered_map<uint64_t, PcUploadEntry> pcUploads;
    uint64_t pcUploadBytes = 0ull;
    static constexpr uint64_t kMaxPcUploadBytes = 64ull * 1024ull * 1024ull;
    std::array<uint32_t, 512> pcClut{};
    bool pcClutValid = false;
    bool gpuClutDirty = false;

    // Active FBO target state
    bool passActive = false;
    bool depthDirty = false;
    bool stencilValid = false;
    bool curDepthLoaded = false;
    uint32_t curFbp = 0, curFbw = 0, curFpsm = 0, curZbp = 0, curZpsm = 0;
    uint32_t curW = 0, curH = 0;
    uint32_t curScaledW = 0, curScaledH = 0;
    uint32_t framePageFirst = 0, framePageCount = 0;
    uint32_t depthPageFirst = 0, depthPageCount = 0;

    // VRAM-free metrics
    uint64_t statRtLoads = 0, statRtStores = 0, statDirectClears = 0, statDirectPresent = 0;
    uint64_t statRttDirect = 0, statPcTexDec = 0, statPcClut = 0, statVramTexDec = 0;

    // Queued vertices + draw calls within the current FBO pass
    std::vector<HavenNativeGlNS::GlVert> verts;
    std::vector<HavenNativeGlNS::GlDrawCmd> cmds;

    // VRAM page generation tracking (512 pages of 8 KB each)
    std::array<uint64_t, 512> pageGen{};
    // haven-local: 256-byte block-level content id (16384 blocks x 3 bit planes) for the texture & CLUT cache.
    // Tracking at 256-byte block granularity instead of 8 KB pages prevents small textures (32x32/64x64 T4/T8,
    // sub-page dbp, T4HL/T4HH/T8H) and packed CLUTs sharing a page from falsely invalidating each other.
    // Planes: 0 = RGB (bits 0-23 of 32-bit pixel), 1 = alpha low nibble (T4HL), 2 = alpha high nibble (T4HH);
    // T8H = planes 1+2. Formats with their own page layout (16/8/4-bit, Z16) use all three.
    std::array<std::array<uint64_t, 3>, 16384> blockContent{};
    uint64_t vramEpoch = 1ull;

    static uint32_t havenPlaneMask(uint32_t psm)
    {
        switch (psm)
        {
        case 0x01u: case 0x31u: return 1u; // CT24, Z24
        case 0x1Bu: return 6u;             // T8H
        case 0x24u: return 2u;             // T4HL
        case 0x2Cu: return 4u;             // T4HH
        default: return 7u;
        }
    }
    void setBlockFresh(uint32_t b, uint64_t id)
    {
        auto &c = blockContent[b & 16383u];
        c[0] = c[1] = c[2] = id;
    }
    void setPageFresh(uint32_t p, uint64_t id)
    {
        const uint32_t base = (p & 511u) * 32u;
        for (uint32_t i = 0; i < 32u; ++i)
        {
            auto &c = blockContent[base + i];
            c[0] = c[1] = c[2] = id;
        }
        ++vramEpoch;
    }
    static uint64_t havenMix64(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
        h *= 0xFF51AFD7ED558CCDull;
        return h ^ (h >> 33);
    }
    uint64_t contentKeyPages(uint32_t first, uint32_t count, uint32_t psm) const
    {
        const uint32_t mask = havenPlaneMask(psm);
        uint64_t h = 0x84222325CBF29CE4ull ^ count ^ (static_cast<uint64_t>(mask) << 32);
        const uint32_t n = std::min<uint32_t>(count, 512u);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t base = ((first + i) & 511u) * 32u;
            for (uint32_t b = 0; b < 32u; ++b)
            {
                const auto &c = blockContent[base + b];
                if (mask & 1u) h = havenMix64(h, c[0]);
                if (mask & 2u) h = havenMix64(h, c[1]);
                if (mask & 4u) h = havenMix64(h, c[2]);
            }
        }
        return h;
    }
    uint64_t contentKeyRect(uint32_t bp, uint32_t bw, uint32_t psm,
                            uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                            uint32_t fallbackPageFirst, uint32_t fallbackPageCount) const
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
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        const uint64_t count = (x1 >= x0 && y1 >= y0)
                                   ? uint64_t(x1 / bwid - x0 / bwid + 1u) * uint64_t(y1 / bhei - y0 / bhei + 1u)
                                   : 0ull;
        if (!fm.valid || count == 0u || count > 4096u)
            return contentKeyPages(fallbackPageFirst, fallbackPageCount, psm);
        const uint32_t mask = havenPlaneMask(psm);
        uint64_t h = 0x517CC1B727220A95ull ^ count ^ (static_cast<uint64_t>(mask) << 32);
        for (uint32_t y = y0 - y0 % bhei; y <= y1; y += bhei)
        {
            for (uint32_t x = x0 - x0 % bwid; x <= x1; x += bwid)
            {
                const uint32_t b = (HavenGsAddr::element(fm.layout, bp, effBw, x, y) / perBlock) & 16383u;
                const auto &c = blockContent[b];
                if (mask & 1u) h = havenMix64(h, c[0]);
                if (mask & 2u) h = havenMix64(h, c[1]);
                if (mask & 4u) h = havenMix64(h, c[2]);
            }
        }
        return h;
    }
    uint64_t nextGen = 2ull;

    // Last CLUT load metadata for cross-frame texture cache persistence
    uint32_t lastClutCbp = 0, lastClutCpsm = 0, lastClutCsm = 0, lastClutCsa = 0;
    uint64_t lastClutGen = 0;
    uint64_t clutEpoch = 1ull;
    bool lastClutCacheable = false;

    // Direct-mapped L1 texture hit cache: validates via maxPageGen (1-8 pages) + CLUT content generation
    // so switching back to previously-loaded CLUTs hits L1 without re-hashing texture blocks.
    struct FastTexEntry
    {
        uint64_t keyLo = 0, keyHi = 0;
        uint64_t maxPGen = 0;
        uint64_t clutGen = 0;
        uint64_t cacheEvictGen = 0;
        GLuint texId = 0;
        uint64_t *lastUsedPtr = nullptr; // points into texCache node; valid while cacheEvictGen == cacheEvictEpoch
    };
    std::array<FastTexEntry, 16384> fastTex{};
    uint64_t cacheEvictEpoch = 1ull;

    // LRU decoded GL texture cache + fence-gated non-blocking recycling pool
    static constexpr size_t kMaxTexCache = 32768u; // haven-local: 10x draw distance + max LOD needs >6k textures a frame
    static constexpr size_t kEvictBatch = 512u;
    static constexpr size_t kMaxPoolTex = 16384u;
    static constexpr uint64_t kMaxTexCacheBytes = 320ull * 1024ull * 1024ull; // haven-local: VRAM on 8 GB laptops at 200%
    uint64_t texCacheBytes = 0;
    struct RetiredBatch
    {
        GLsync fence = nullptr;
        std::vector<std::tuple<GLuint, uint32_t, uint32_t>> texs;
    };
    std::deque<RetiredBatch> retiredBatches;
    std::unordered_map<uint64_t, std::vector<GLuint>> readyPool;
    size_t readyPoolCount = 0;
    uint64_t statShadowA7 = 0, statRttPal = 0; // haven-local (#20 stage 2)
    uint64_t statTexMissClut = 0, statTexMissGen = 0, statTexMissNew = 0, statPoolReuse = 0, statPoolAllocs = 0, statPoolDel = 0, statEvicts = 0;
    uint32_t lastAllocW = 0, lastAllocH = 0;
    double tmTex[6] = {}; // mat, key, evict, poolAlloc, pcDec, vramDec
    std::unordered_map<uint64_t, uint64_t> texSeenGen; // key without generations -> last texGen (diagnostics)
    std::unordered_map<uint64_t, HavenNativeGlNS::TexCacheKey> rttLatestKey; // haven-local (Bug 4): latest live RTT entry per slot
    std::unordered_map<HavenNativeGlNS::TexCacheKey, HavenNativeGlNS::TexCacheEntry, HavenNativeGlNS::TexCacheKeyHash> texCache;
    uint64_t texClock = 0;

    // Stats (printed alongside [haven-gpu] when PS2X_GS_GPU_DEBUG=1)
    uint64_t statDateSkipped = 0, statDateRectSyncs = 0, statDateFullSyncs = 0;
    uint64_t statStrips = 0, statTris = 0, statDrawCalls = 0, statPasses = 0, statTexHits = 0, statTexL1Hits = 0, statTexMisses = 0, statFallbacks = 0;
    uint64_t statWhy[13] = {}; // haven-local: fallback reasons (see havenGlWhy; 12 = fb-wrap)
    // haven-local: CPU ms per stats interval spent in the GL path (beginPass, endPass, flushVerts, texture,
    // strip submit, compute fallback, compute submit, compute flushDraws)
    double tmGl[8] = {};
    double gpuProfMs[12] = {};
    uint64_t gpuProfCnt[12] = {};
    static bool gpuProfEnabled()
    {
        static const bool on = (std::getenv("PS2X_GL_GPUTIME") && std::getenv("PS2X_GL_GPUTIME")[0] != '0');
        return on;
    }
    // haven-local: GPU time per kind of work, from GL timestamp queries (PS2X_GL_GPUTIME=1). The queries are read
    // back a few frames later without waiting, so the game runs at its normal speed while it is measured.
    //   slots: 0 draw, 1 rttPal, 2 rttCopy, 3 lmZCopy, 4 lmBit, 5 rtLoad, 6 rtStore, 7 shadow, 8 texUp, 9 mips,
    //          10 present, 11 msaa
    static constexpr int kGpuProfSlots = 12;
    struct GpuTsPending { GLuint q0, q1; int slot; };
    std::deque<GpuTsPending> gpuTsPending;
    std::vector<GLuint> gpuTsFree;
    uint64_t gpuTsLastFrame = 0ull;
    double gpuFrameSpanMs = 0.0;
    uint64_t gpuFrameCount = 0ull;
    GLuint gpuTsQuery(HavenGL &gl)
    {
        if (gpuTsFree.empty())
        {
            GLuint ids[256];
            gl.GenQueries(256, ids);
            gpuTsFree.insert(gpuTsFree.end(), ids, ids + 256);
        }
        const GLuint q = gpuTsFree.back();
        gpuTsFree.pop_back();
        return q;
    }
    void gpuTsPoll(HavenGL &gl)
    {
        while (!gpuTsPending.empty())
        {
            const GpuTsPending p = gpuTsPending.front();
            GLint avail = 0;
            gl.GetQueryObjectiv(p.q1 ? p.q1 : p.q0, HGL_QUERY_RESULT_AVAILABLE, &avail);
            if (!avail)
                break;
            GLuint64 t0 = 0, t1 = 0;
            gl.GetQueryObjectui64v(p.q0, HGL_QUERY_RESULT, &t0);
            if (p.q1)
            {
                gl.GetQueryObjectui64v(p.q1, HGL_QUERY_RESULT, &t1);
                if (p.slot >= 0 && p.slot < kGpuProfSlots && t1 >= t0)
                {
                    gpuProfMs[p.slot] += static_cast<double>(t1 - t0) / 1.0e6;
                    ++gpuProfCnt[p.slot];
                }
                gpuTsFree.push_back(p.q1);
            }
            else
            {
                // frame marker (end of each presented frame): GPU timeline between consecutive frames
                if (gpuTsLastFrame != 0ull && t0 > gpuTsLastFrame && t0 - gpuTsLastFrame < 1000000000ull)
                {
                    gpuFrameSpanMs += static_cast<double>(t0 - gpuTsLastFrame) / 1.0e6;
                    ++gpuFrameCount;
                }
                gpuTsLastFrame = t0;
            }
            gpuTsFree.push_back(p.q0);
            gpuTsPending.pop_front();
        }
    }
    void gpuTsFrameMark(HavenGL &gl)
    {
        if (!gpuProfEnabled())
            return;
        const GLuint q = gpuTsQuery(gl);
        gl.QueryCounter(q, HGL_TIMESTAMP);
        gpuTsPending.push_back(GpuTsPending{q, 0u, -1});
        gpuTsPoll(gl);
    }
    struct GpuProfScope
    {
        HavenNativeGl &o;
        HavenGL &gl;
        int slot;
        GLuint q0 = 0u;
        GpuProfScope(HavenNativeGl &owner, HavenGL &g, int s) : o(owner), gl(g), slot(s)
        {
            if (gpuProfEnabled())
            {
                q0 = o.gpuTsQuery(gl);
                gl.QueryCounter(q0, HGL_TIMESTAMP);
            }
        }
        ~GpuProfScope()
        {
            if (!q0)
                return;
            const GLuint q1 = o.gpuTsQuery(gl);
            gl.QueryCounter(q1, HGL_TIMESTAMP);
            o.gpuTsPending.push_back(GpuTsPending{q0, q1, slot});
            if (o.gpuTsPending.size() > 4096u)
                o.gpuTsPoll(gl);
        }
    };
    struct GlTimer
    {
        double &slot;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        explicit GlTimer(double &d) : slot(d) {}
        ~GlTimer() { slot += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
    };

    static GLuint compileGfx(HavenGL &gl, const char *vsSrc, const char *fsSrc, const char *name)
    {
        auto comp = [&](GLenum type, const char *src) -> GLuint
        {
            GLuint sh = gl.CreateShader(type);
            gl.ShaderSource(sh, 1, &src, nullptr);
            gl.CompileShader(sh);
            GLint ok = 0;
            gl.GetShaderiv(sh, HGL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[4096] = {};
                gl.GetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
                std::cerr << "[haven-gl] " << name << " shader compile failed:\n" << log << std::endl;
                gl.DeleteShader(sh);
                return 0;
            }
            return sh;
        };
        GLuint vs = comp(HGL_VERTEX_SHADER, vsSrc);
        GLuint fs = comp(HGL_FRAGMENT_SHADER, fsSrc);
        if (!vs || !fs)
        {
            if (vs) gl.DeleteShader(vs);
            if (fs) gl.DeleteShader(fs);
            return 0;
        }
        GLuint prog = gl.CreateProgram();
        gl.AttachShader(prog, vs);
        gl.AttachShader(prog, fs);
        gl.LinkProgram(prog);
        GLint ok = 0;
        gl.GetProgramiv(prog, HGL_LINK_STATUS, &ok);
        gl.DeleteShader(vs);
        gl.DeleteShader(fs);
        if (!ok)
        {
            char log[4096] = {};
            gl.GetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
            std::cerr << "[haven-gl] " << name << " program link failed:\n" << log << std::endl;
            gl.DeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    static GLuint compileComp(HavenGL &gl, const char *body, const char *name)
    {
        std::string src = "#version 430\n";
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
            std::cerr << "[haven-gl] " << name << " compute compile failed:\n" << log << std::endl;
            gl.DeleteShader(sh);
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
            std::cerr << "[haven-gl] " << name << " compute link failed:\n" << log << std::endl;
            gl.DeleteProgram(prog);
            return 0;
        }
        return prog;
    }

    bool init(HavenGL &gl)
    {
        enabled = havenNativeGlOn();
        vramFree = enabled && HavenNativeGlNS::havenVramFreeOn();
        pageGen.fill(1ull);
        if (!enabled)
            return true;

        std::string loadFs = "#version 430\n";
        loadFs += kHavenGsTablesGlsl;
        loadFs += kHavenGsCommonGlsl;
        loadFs += HavenNativeGlNS::kLoadTargetFsBody;

        progLoad = compileGfx(gl, HavenNativeGlNS::kLoadTargetVs, loadFs.c_str(), "loadTarget");
        progStore = compileComp(gl, HavenNativeGlNS::kStoreTargetCsBody, "storeTarget");
        progDecodeTex = compileComp(gl, HavenNativeGlNS::kDecodeTexCsBody, "decodeTex");
        progCopyRtTex = compileComp(gl, HavenNativeGlNS::kCopyRtTexCsBody, "copyRtTex");
        progDraw = compileGfx(gl, HavenNativeGlNS::kDrawVs, HavenNativeGlNS::kDrawFs, "nativeDraw");
        progDateStencil = compileGfx(gl, HavenNativeGlNS::kLoadTargetVs, HavenNativeGlNS::kDateStencilFs, "dateStencil");
        progSeedMsaaDepth = compileGfx(gl, HavenNativeGlNS::kLoadTargetVs, HavenNativeGlNS::kSeedMsaaDepthFs, "seedMsaaDepth");
        progResolveMsaaDepth = compileGfx(gl, HavenNativeGlNS::kLoadTargetVs, HavenNativeGlNS::kResolveMsaaDepthFs, "resolveMsaaDepth");
        if (!progLoad || !progStore || !progDecodeTex || !progCopyRtTex || !progDraw || !progDateStencil ||
            !progSeedMsaaDepth || !progResolveMsaaDepth)
        {
            enabled = false;
            vramFree = false;
            return false;
        }

        uLoadTarget = gl.GetUniformLocation(progLoad, "uTarget");
        uLoadTarget2 = gl.GetUniformLocation(progLoad, "uTarget2");
        uLoadScaleInv = gl.GetUniformLocation(progLoad, "uLoadScaleInv");
        uStoreTarget = gl.GetUniformLocation(progStore, "uTarget");
        uStoreTarget2 = gl.GetUniformLocation(progStore, "uTarget2");
        uStoreScale = gl.GetUniformLocation(progStore, "uStoreScale");
        uDecA = gl.GetUniformLocation(progDecodeTex, "uTexA");
        uDecB = gl.GetUniformLocation(progDecodeTex, "uTexB");
        uDecC = gl.GetUniformLocation(progDecodeTex, "uTexC");
        uCopyRt = gl.GetUniformLocation(progCopyRtTex, "uCopy");
        uCopyScale = gl.GetUniformLocation(progCopyRtTex, "uCopyScale");
        uCopyRegion = gl.GetUniformLocation(progCopyRtTex, "uCopyRegion");
        initShadowNative(gl);
        uDrawInvFb = gl.GetUniformLocation(progDraw, "uInvFbSize");
        uDrawMode = gl.GetUniformLocation(progDraw, "uMode");
        uDrawAlpha = gl.GetUniformLocation(progDraw, "uAlpha");
        uDrawClamp = gl.GetUniformLocation(progDraw, "uClamp");
        uDrawFog = gl.GetUniformLocation(progDraw, "uFogCol");

        gl.GenFramebuffers(1, &fbo);
        gl.GenFramebuffers(1, &fboStencil);
        gl.GenVertexArrays(1, &vaoEmpty);
        gl.GenVertexArrays(1, &vaoDraw);
        gl.GenBuffers(1, &vboDraw);
        gl.BindVertexArray(vaoDraw);
        gl.BindBuffer(HGL_ARRAY_BUFFER, vboDraw);
        capVbo = 65536u * sizeof(HavenNativeGlNS::GlVert);
        gl.BufferData(HGL_ARRAY_BUFFER, static_cast<GLsizeiptr>(capVbo), nullptr, HGL_STREAM_DRAW);
        gl.EnableVertexAttribArray(0);
        gl.VertexAttribPointer(0, 2, HGL_FLOAT, HGL_FALSE, sizeof(HavenNativeGlNS::GlVert), reinterpret_cast<void *>(0));
        gl.EnableVertexAttribArray(1);
        gl.VertexAttribPointer(1, 1, HGL_FLOAT, HGL_FALSE, sizeof(HavenNativeGlNS::GlVert), reinterpret_cast<void *>(8));
        gl.EnableVertexAttribArray(2);
        gl.VertexAttribPointer(2, 3, HGL_FLOAT, HGL_FALSE, sizeof(HavenNativeGlNS::GlVert), reinterpret_cast<void *>(12));
        gl.EnableVertexAttribArray(3);
        gl.VertexAttribPointer(3, 4, HGL_UNSIGNED_BYTE, HGL_TRUE, sizeof(HavenNativeGlNS::GlVert), reinterpret_cast<void *>(24));
        gl.EnableVertexAttribArray(4);
        gl.VertexAttribPointer(4, 4, HGL_UNSIGNED_BYTE, HGL_TRUE, sizeof(HavenNativeGlNS::GlVert), reinterpret_cast<void *>(28));
        gl.BindVertexArray(0);

        // Load saved PC graphics settings (idempotent) and query hardware MSAA / AF limits
        havenLoadGfxSettings();
        {
            GLint maxS = 1;
            gl.GetIntegerv(HGL_MAX_SAMPLES, &maxS);
            maxMsaaSupported = std::max(1, std::min<int>(maxS, 8));
            GLfloat maxA = 1.0f;
            gl.GetFloatv(HGL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maxA);
            if (gl.GetError() != HGL_NO_ERROR || maxA < 1.0f) maxA = 1.0f;
            maxAnisoSupported = std::max(1, std::min<int>(static_cast<int>(maxA + 0.5f), 16));
            havenGfxSettings().maxMsaaSupported.store(maxMsaaSupported);
            havenGfxSettings().maxAnisoSupported.store(maxAnisoSupported);
        }

        // Pre-warm readyPool on an idle GPU (~0.02 ms/tex at init vs multi-ms GPU sync mid-frame on NVIDIA)
        curResScale = havenGetInternalScale();
        curResScaleX = havenGetInternalScaleX();
        mipStorageOn = (std::min(havenGfxSettings().anisoLevel.load(std::memory_order_relaxed), maxAnisoSupported) > 1);
        prewarmPool(gl, mipStorageOn);

        ready = (gl.GetError() == HGL_NO_ERROR);
        if (ready)
            std::cerr << "[haven-gl] Native OpenGL 4.3 hardware rasterizer ready ("
                      << (vramFree ? "VRAM-free targets & PC textures ON, PS2X_VRAM_FREE=0 to disable"
                                   : "eager bufVram mode (PS2X_VRAM_FREE=0)")
                      << ")" << std::endl;
        return ready;
    }

    void prewarmPool(HavenGL &gl, bool withMips)
    {
        for (uint32_t w = 8u; w <= 512u; w <<= 1u)
        {
            for (uint32_t h = 8u; h <= 512u; h <<= 1u)
            {
                const uint64_t px = static_cast<uint64_t>(w) * h;
                uint32_t n = 32u;
                if (w == h && w == 64u) n = 512u;
                else if (w == h && w == 128u) n = 512u;
                else if (w == h && w == 32u) n = 384u;
                else if (px <= 4096u) n = 64u;
                else if (px <= 16384u) n = 128u;
                else if (px <= 65536u) n = 128u;
                else if (px <= 131072u) n = 64u;
                else n = 32u;
                const uint64_t szKey = (static_cast<uint64_t>(w) << 32) | h;
                const GLsizei levels = withMips ? calcMipLevels(w, h) : 1;
                auto &vec = readyPool[szKey];
                vec.reserve(vec.size() + n);
                std::vector<GLuint> ids(n, 0);
                gl.GenTextures(static_cast<GLsizei>(n), ids.data());
                for (GLuint id : ids)
                {
                    gl.BindTexture(HGL_TEXTURE_2D, id);
                    gl.TexStorage2D(HGL_TEXTURE_2D, levels, HGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
                    vec.push_back(id);
                    ++readyPoolCount;
                }
            }
        }
        static const struct { uint32_t w, h, n; } kExtraPw[] = {
            {1024u, 128u, 32u}, {1024u, 256u, 48u}, {1024u, 512u, 16u}, {256u, 1024u, 16u}, {512u, 1024u, 16u}
        };
        for (const auto &pw : kExtraPw)
        {
            const uint64_t szKey = (static_cast<uint64_t>(pw.w) << 32) | pw.h;
            const GLsizei levels = withMips ? calcMipLevels(pw.w, pw.h) : 1;
            auto &vec = readyPool[szKey];
            vec.reserve(vec.size() + pw.n);
            std::vector<GLuint> ids(pw.n, 0);
            gl.GenTextures(static_cast<GLsizei>(pw.n), ids.data());
            for (GLuint id : ids)
            {
                gl.BindTexture(HGL_TEXTURE_2D, id);
                gl.TexStorage2D(HGL_TEXTURE_2D, levels, HGL_RGBA8, static_cast<GLsizei>(pw.w), static_cast<GLsizei>(pw.h));
                vec.push_back(id);
                ++readyPoolCount;
            }
        }
        gl.BindTexture(HGL_TEXTURE_2D, 0);
    }

    void syncMipStorageMode(HavenGL &gl)
    {
        const bool wantMips = (std::min(havenGfxSettings().anisoLevel.load(std::memory_order_relaxed), maxAnisoSupported) > 1);
        if (wantMips == mipStorageOn)
            return;
        if (passActive)
            flushVerts(gl);
        gl.Finish();
        ++cacheEvictEpoch;
        for (auto &kv : texCache)
            if (kv.second.tex) gl.DeleteTextures(1, &kv.second.tex);
        texCache.clear();
        rttLatestKey.clear();
        texCacheBytes = 0ull;
        mipsValid.clear();
        for (auto &rb : retiredBatches)
        {
            if (rb.fence) gl.DeleteSync(rb.fence);
            for (const auto &[tex, w, h] : rb.texs)
                if (tex) gl.DeleteTextures(1, &tex);
        }
        retiredBatches.clear();
        for (auto &kv : readyPool)
            if (!kv.second.empty())
                gl.DeleteTextures(static_cast<GLsizei>(kv.second.size()), kv.second.data());
        readyPool.clear();
        readyPoolCount = 0;
        mipStorageOn = wantMips;
        prewarmPool(gl, mipStorageOn);
    }

    void syncInternalScale(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables)
    {
        flushLightMaskBatch(gl);
        const float wantScale = havenGetInternalScale();
        const float wantScaleX = havenGetInternalScaleX();
        if (std::fabs(wantScale - curResScale) <= 0.001f && std::fabs(wantScaleX - curResScaleX) <= 0.001f)
            return;
        materializeAll(gl, bufVram, bufSnap, bufTables);
        gl.Finish();
        for (auto &kv : fboCache)
            if (kv.second) gl.DeleteFramebuffers(1, &kv.second);
        fboCache.clear();
        for (auto &kv : fboStencilCache)
            if (kv.second) gl.DeleteFramebuffers(1, &kv.second);
        fboStencilCache.clear();
        for (auto &kv : colorSurfaces)
        {
            if (kv.second.texColor) gl.DeleteTextures(1, &kv.second.texColor);
            if (kv.second.texRttCopy) gl.DeleteTextures(1, &kv.second.texRttCopy);
            if (kv.second.texPalCopy) gl.DeleteTextures(1, &kv.second.texPalCopy);
        }
        colorSurfaces.clear();
        for (auto &kv : depthSurfaces)
            if (kv.second.texDepth) gl.DeleteTextures(1, &kv.second.texDepth);
        depthSurfaces.clear();
        if (msaaFbo) { gl.DeleteFramebuffers(1, &msaaFbo); msaaFbo = 0; }
        if (dstSnapFbo) { gl.DeleteFramebuffers(1, &dstSnapFbo); dstSnapFbo = 0; }
        if (dstSnapTex) { gl.DeleteTextures(1, &dstSnapTex); dstSnapTex = 0; }
        dstSnapW = dstSnapH = 0;
        if (msaaColorRb) { gl.DeleteRenderbuffers(1, &msaaColorRb); msaaColorRb = 0; }
        if (msaaDepthTex) { gl.DeleteTextures(1, &msaaDepthTex); msaaDepthTex = 0; }
        msaaW = msaaH = 0; msaaSamplesAlloc = 0;
        activeColor = nullptr;
        activeDepth = nullptr;
        activeFbo = 0;
        activeFboStencil = 0;
        // Clear cached RTT textures so stale 1x/previous-scale copies are never reused
        for (auto &kv : texCache)
            if (kv.second.tex) gl.DeleteTextures(1, &kv.second.tex);
        texCache.clear();
        rttLatestKey.clear();
        texCacheBytes = 0ull;
        for (auto &e : fastTex) e = FastTexEntry{};
        ++cacheEvictEpoch;
        releaseLargePooled(gl); // Item #15: old-size render-target copies would otherwise stay in VRAM
        mipsValid.clear();
        curResScale = wantScale;
        curResScaleX = wantScaleX;
    }

    void ensureFbo(HavenGL &gl, uint32_t w, uint32_t h)
    {
        if (fboW >= w && fboH >= h && texColor != 0 && texDepth != 0)
            return;
        uint32_t nw = std::max(w, fboW);
        uint32_t nh = std::max(h, fboH);
        nw = std::max<uint32_t>(nw, 640u);
        nh = std::max<uint32_t>(nh, 512u);
        if (texColor) gl.DeleteTextures(1, &texColor);
        if (texDepth) gl.DeleteTextures(1, &texDepth);
        gl.GenTextures(1, &texColor);
        gl.BindTexture(HGL_TEXTURE_2D, texColor);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(nw), static_cast<GLsizei>(nh));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);

        gl.GenTextures(1, &texDepth);
        gl.BindTexture(HGL_TEXTURE_2D, texDepth);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_DEPTH32F_STENCIL8, static_cast<GLsizei>(nw), static_cast<GLsizei>(nh));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_DEPTH_STENCIL_TEXTURE_MODE, HGL_DEPTH_COMPONENT);

        gl.BindFramebuffer(HGL_FRAMEBUFFER, fbo);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, texColor, 0);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_DEPTH_STENCIL_ATTACHMENT, HGL_TEXTURE_2D, texDepth, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, fboStencil);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_DEPTH_STENCIL_ATTACHMENT, HGL_TEXTURE_2D, texDepth, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        fboW = nw;
        fboH = nh;
    }

    void bumpAllPages()
    {
        const uint64_t g = nextGen++;
        pageGen.fill(g);
        for (uint32_t p = 0; p < 512u; ++p)
            setPageFresh(p, g | 0x8000000000000000ull);
        lastClutCacheable = false;
    }

    void bumpPages(uint32_t first, uint32_t count)
    {
        const uint64_t g = nextGen++;
        const uint32_t n = std::min<uint32_t>(count, 512u);
        for (uint32_t i = 0; i < n; ++i)
        {
            pageGen[(first + i) & 511u] = g;
            setPageFresh(first + i, g | 0x8000000000000000ull);
        }
    }

    uint64_t maxPageGen(uint32_t first, uint32_t count) const
    {
        uint64_t m = 0;
        const uint32_t n = std::min<uint32_t>(count, 512u);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint64_t g = pageGen[(first + i) & 511u];
            if (g > m) m = g;
        }
        return m;
    }

    static bool pagesOverlap(uint32_t af, uint32_t ac, uint32_t bf, uint32_t bc)
    {
        if (ac == 0u || bc == 0u) return false;
        if (ac >= 512u || bc >= 512u) return true;
        const uint32_t d1 = (bf + 512u - af) & 511u;
        const uint32_t d2 = (af + 512u - bf) & 511u;
        return d1 < ac || d2 < bc;
    }

    static uint64_t colorSurfKey(uint32_t fbp, uint32_t fbw) { return (static_cast<uint64_t>(fbp) << 16) | fbw; }
    static uint64_t depthSurfKey(uint32_t zbp, uint32_t fbw, uint32_t zpsm)
    {
        return (static_cast<uint64_t>(zbp) << 24) | (static_cast<uint64_t>(fbw) << 8) | (zpsm & 0xFFu);
    }
    static uint64_t pcUploadKey(uint32_t dbp, uint32_t dbw, uint32_t dpsm)
    {
        return (static_cast<uint64_t>(dbp) << 24) | (static_cast<uint64_t>(dbw) << 8) | (dpsm & 0xFFu);
    }

    void purgeFbosForTex(HavenGL &gl, GLuint tex)
    {
        if (tex == 0u) return;
        for (auto it = fboCache.begin(); it != fboCache.end(); )
        {
            const GLuint c = static_cast<GLuint>(it->first >> 32);
            const GLuint d = static_cast<GLuint>(it->first & 0xFFFFFFFFull);
            if (c == tex || d == tex)
            {
                gl.DeleteFramebuffers(1, &it->second);
                it = fboCache.erase(it);
            }
            else ++it;
        }
        auto sit = fboStencilCache.find(tex);
        if (sit != fboStencilCache.end())
        {
            gl.DeleteFramebuffers(1, &sit->second);
            fboStencilCache.erase(sit);
        }
    }

    GLuint getOrCreateFbo(HavenGL &gl, GLuint cTex, GLuint dTex)
    {
        const uint64_t k = (static_cast<uint64_t>(cTex) << 32) | dTex;
        auto it = fboCache.find(k);
        if (it != fboCache.end())
            return it->second;
        GLuint id = 0;
        gl.GenFramebuffers(1, &id);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, id);
        if (cTex) gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_COLOR_ATTACHMENT0, HGL_TEXTURE_2D, cTex, 0);
        if (dTex) gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_DEPTH_STENCIL_ATTACHMENT, HGL_TEXTURE_2D, dTex, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        fboCache.emplace(k, id);
        return id;
    }

    GLuint getOrCreateStencilFbo(HavenGL &gl, GLuint dTex)
    {
        auto it = fboStencilCache.find(dTex);
        if (it != fboStencilCache.end())
            return it->second;
        GLuint id = 0;
        gl.GenFramebuffers(1, &id);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, id);
        gl.FramebufferTexture2D(HGL_FRAMEBUFFER, HGL_DEPTH_STENCIL_ATTACHMENT, HGL_TEXTURE_2D, dTex, 0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        fboStencilCache.emplace(dTex, id);
        return id;
    }

    void bumpPagesMasked(uint32_t first, uint32_t count, uint32_t psm)
    {
        const uint64_t g = nextGen++;
        const uint64_t fresh = g | 0x8000000000000000ull;
        const uint32_t planes = havenPlaneMask(psm);
        const uint32_t n = std::min<uint32_t>(count, 512u);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t p = (first + i) & 511u;
            pageGen[p] = g;
            const uint32_t base = p * 32u;
            for (uint32_t b = 0; b < 32u; ++b)
            {
                auto &c = blockContent[base + b];
                if (planes & 1u) c[0] = fresh;
                if (planes & 2u) c[1] = fresh;
                if (planes & 4u) c[2] = fresh;
            }
        }
        ++vramEpoch;
    }

    void storeColorSurface(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables, ColorSurface &cs)
    {
        flushLightMaskBatch(gl);
        if (!cs.vramDirty || !cs.texColor)
            return;
        GpuProfScope gp_(*this, gl, 6);
        gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
        const uint32_t storePsm = cs.alphaWritten ? 0x00u : 0x01u; // CT32 or CT24
        gl.UseProgram(progStore);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
        gl.ActiveTexture(HGL_TEXTURE0);
        gl.BindTexture(HGL_TEXTURE_2D, cs.texColor);
        gl.Uniform4ui(uStoreTarget, cs.fbp, storePsm, cs.fbw, 0u);
        gl.Uniform4ui(uStoreTarget2, 0x31u, cs.w, cs.h, 1u); // bit0 = storeColor only
        gl.Uniform2f(uStoreScale, static_cast<float>(cs.scaledW) / static_cast<float>(std::max(cs.w, 1u)),
                     static_cast<float>(cs.scaledH) / static_cast<float>(std::max(cs.h, 1u)));
        gl.DispatchCompute((cs.w + 15u) / 16u, (cs.h + 15u) / 16u, 1u);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        bumpPagesMasked(cs.pageFirst, cs.pageCount, storePsm);
        cs.vramDirty = false;
        cs.alphaWritten = false;
        ++statRtStores;
    }

    void storeDepthSurface(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables, DepthSurface &ds)
    {
        flushLightMaskBatch(gl);
        if (!ds.vramDirty || !ds.texDepth)
            return;
        GpuProfScope gp_(*this, gl, 6);
        gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
        gl.UseProgram(progStore);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
        gl.ActiveTexture(HGL_TEXTURE1);
        gl.BindTexture(HGL_TEXTURE_2D, ds.texDepth);
        gl.Uniform4ui(uStoreTarget, 0u, 0x00u, ds.fbw, ds.zbp);
        gl.Uniform4ui(uStoreTarget2, ds.zpsm, ds.w, ds.h, 2u); // bit1 = storeDepth only
        gl.Uniform2f(uStoreScale, static_cast<float>(ds.scaledW) / static_cast<float>(std::max(ds.w, 1u)),
                     static_cast<float>(ds.scaledH) / static_cast<float>(std::max(ds.h, 1u)));
        gl.DispatchCompute((ds.w + 15u) / 16u, (ds.h + 15u) / 16u, 1u);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        bumpPagesMasked(ds.pageFirst, ds.pageCount, ds.zpsm);
        ds.vramDirty = false;
        ++statRtStores;
    }

    bool hasDirtySurfaceOnPages(uint32_t first, uint32_t count) const
    {
        if (!vramFree || count == 0u)
            return false;
        for (const auto &kv : colorSurfaces)
            if (kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, first, count))
                return true;
        for (const auto &kv : depthSurfaces)
            if (kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, first, count))
                return true;
        return false;
    }

    void materializePages(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables, uint32_t first, uint32_t count)
    {
        if (!ready || count == 0u)
            return;
        if (!vramFree)
        {
            if (spanOverlapsActive(first, count))
                endPass(gl, bufVram, bufSnap, bufTables);
            return;
        }
        if (passActive && spanOverlapsActive(first, count))
            flushVerts(gl);
        for (auto &kv : colorSurfaces)
            if (kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, first, count))
                storeColorSurface(gl, bufVram, bufSnap, bufTables, kv.second);
        for (auto &kv : depthSurfaces)
            if (kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, first, count))
                storeDepthSurface(gl, bufVram, bufSnap, bufTables, kv.second);
    }

    void materializeAll(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables)
    {
        if (!ready)
            return;
        if (!vramFree)
        {
            endPass(gl, bufVram, bufSnap, bufTables);
            return;
        }
        if (passActive)
            flushVerts(gl);
        flushLightMaskBatch(gl);
        for (auto &kv : colorSurfaces)
            if (kv.second.vramDirty)
                storeColorSurface(gl, bufVram, bufSnap, bufTables, kv.second);
        for (auto &kv : depthSurfaces)
            if (kv.second.vramDirty)
                storeDepthSurface(gl, bufVram, bufSnap, bufTables, kv.second);
        passActive = false;
        activeColor = nullptr;
        activeDepth = nullptr;
    }

    void invalidatePages(uint32_t first, uint32_t count)
    {
        if (!vramFree || count == 0u)
            return;
        if (passActive && spanOverlapsActive(first, count))
        {
            passActive = false;
            activeColor = nullptr;
            activeDepth = nullptr;
        }
        for (auto &kv : colorSurfaces)
        {
            auto &cs = kv.second;
            if (cs.gpuValid && pagesOverlap(cs.pageFirst, cs.pageCount, first, count))
                cs.invalidateGpu(true);
        }
        for (auto &kv : depthSurfaces)
        {
            auto &ds = kv.second;
            if (ds.gpuValid && pagesOverlap(ds.pageFirst, ds.pageCount, first, count))
            {
                ds.gpuValid = false;
                ds.vramDirty = false;
                ds.stencilValid = false;
            }
        }
    }

    void invalidateAllSurfaces()
    {
        invalidatePages(0u, 512u);
        pcUploads.clear();
        pcUploadBytes = 0ull;
        pcClutValid = false;
        gpuClutDirty = false;
    }

    // haven-local (#20 stage 2): build the page-local CT32 pixel -> CT16 (high half) table and the two programs.
    // The table is checked against the GS layout: low half must be at (x - 8, y) in the same CT16 page, otherwise
    // the native shadow pass stays off and the compute GS keeps doing it.
    void initShadowNative(HavenGL &gl)
    {
        static const bool off = []() { const char *v = std::getenv("PS2X_NATIVE_SHADOW"); return v && v[0] == '0'; }();
        if (off)
            return;
        std::vector<uint32_t> half16(64u * 64u, 0xFFFFFFFFu); // CT16 halfword index (page-local) -> (x | y << 8)
        for (uint32_t y = 0; y < 64u; ++y)
            for (uint32_t x = 0; x < 64u; ++x)
            {
                const uint32_t h = HavenGsAddr::bitAddress(HavenGsAddr::format(0x02u), 0u, 1u, x, y) / 16u;
                if (h < half16.size())
                    half16[h] = x | (y << 8);
            }
        std::vector<uint32_t> tab(64u * 32u, 0u);
        bool ok = true;
        for (uint32_t y = 0; y < 32u && ok; ++y)
            for (uint32_t x = 0; x < 64u; ++x)
            {
                const uint32_t w = HavenGsAddr::bitAddress(HavenGsAddr::format(0x00u), 0u, 1u, x, y) / 32u;
                if (2u * w + 1u >= half16.size()) { ok = false; break; }
                const uint32_t lo = half16[2u * w], hi = half16[2u * w + 1u];
                if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu || (hi & 0xFFu) != (lo & 0xFFu) + 8u || (hi >> 8) != (lo >> 8))
                {
                    ok = false;
                    break;
                }
                tab[y * 64u + x] = hi;
            }
        if (!ok)
        {
            std::fprintf(stderr, "[haven-gl] native shadow pass disabled (CT16 half layout check failed)\n");
            return;
        }
        progShadowA7 = compileComp(gl, HavenNativeGlNS::kShadowA7CsBody, "shadowA7");
        progRttPal = compileComp(gl, HavenNativeGlNS::kRttPalCsBody, "rttPal");
        progShadowAClr = compileComp(gl, HavenNativeGlNS::kShadowAClrCsBody, "shadowAClr");
        if (!progShadowA7 || !progRttPal || !progShadowAClr)
        {
            progShadowA7 = progRttPal = progShadowAClr = 0;
            return;
        }
        uClrRegion = gl.GetUniformLocation(progShadowAClr, "uShRegion");
        uClrRgb = gl.GetUniformLocation(progShadowAClr, "uShClrRgb");
        gl.GenBuffers(1, &bufShadowTab);
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, bufShadowTab);
        gl.BufferData(HGL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(tab.size() * 4u), tab.data(), HGL_STATIC_DRAW);
        gl.BindBuffer(HGL_SHADER_STORAGE_BUFFER, 0);
        uShRect = gl.GetUniformLocation(progShadowA7, "uShRect");
        uShRegion = gl.GetUniformLocation(progShadowA7, "uShRegion");
        uShScale = gl.GetUniformLocation(progShadowA7, "uShScale");
        uShTexa = gl.GetUniformLocation(progShadowA7, "uShTexa");
        uPalA = gl.GetUniformLocation(progRttPal, "uPalA");
        uPalB = gl.GetUniformLocation(progRttPal, "uPalB");
        uPalRegion = gl.GetUniformLocation(progRttPal, "uPalRegion");
        shadowA7Ok = true;

        const char *lmEnv = std::getenv("PS2X_NATIVE_LIGHTMASK");
        if (!lmEnv || lmEnv[0] != '0')
        {
            progLightZCopy = compileComp(gl, HavenNativeGlNS::kLightZCopyCsBody, "lightZCopy");
            progLightMaskBit = compileComp(gl, HavenNativeGlNS::kLightMaskBitCsBody, "lightMaskBit");
            if (progLightZCopy && progLightMaskBit)
            {
                uLzDstRegion = gl.GetUniformLocation(progLightZCopy, "uDstRegion");
                uLzSrcRect = gl.GetUniformLocation(progLightZCopy, "uSrcRect");
                uLzSurfSizes = gl.GetUniformLocation(progLightZCopy, "uSurfSizes");
                uLzAlphaByte = gl.GetUniformLocation(progLightZCopy, "uAlphaByte");
                uLmRegion = gl.GetUniformLocation(progLightMaskBit, "uRegion");
                uLmSurfSizes = gl.GetUniformLocation(progLightMaskBit, "uSurfSizes");
                uLmPassCount = gl.GetUniformLocation(progLightMaskBit, "uPassCount");
                uLmPasses = gl.GetUniformLocation(progLightMaskBit, "uPasses");
                lightMaskOk = true;
            }
            else
            {
                progLightZCopy = progLightMaskBit = 0;
            }
        }
    }

    // haven-local (#20 stage 2): Haven's shadow pass 4 on the GPU-resident (scaled) CT32 surface: for every CT32
    // pixel whose word holds a CT16 pixel of the strip rect [rx0, rx1) x [ry0, ry1) (the high halves), set alpha
    // bit 7 from green bit 7 through TEXA / TFX. Returns false when the surface is not GPU-resident (caller then
    // lets the compute GS do it).
    bool shadowCopyGreenToAlpha(HavenGL &gl, uint32_t fbpBlock, uint32_t fbw,
                                uint32_t rx0, uint32_t ry0, uint32_t rx1, uint32_t ry1,
                                uint32_t ta0, uint32_t ta1, uint32_t aem, uint32_t tfx, uint32_t va)
    {
        if (!ready || !vramFree || !shadowA7Ok || rx1 <= rx0 || ry1 <= ry0)
            return false;
        flushLightMaskBatch(gl);
        auto it = colorSurfaces.find(colorSurfKey(fbpBlock, fbw));
        if (it == colorSurfaces.end())
            return false;
        ColorSurface &cs = it->second;
        if (!cs.gpuValid || cs.texColor == 0u || cs.w == 0u || cs.h == 0u)
            return false;
        // CT16 and CT32 pages hold the same memory and are numbered the same way (64x64 vs 64x32 pixels).
        const uint32_t x0 = (rx0 / 64u) * 64u, x1 = ((rx1 + 63u) / 64u) * 64u;
        const uint32_t y0 = (ry0 / 64u) * 32u, y1 = ((ry1 + 63u) / 64u) * 32u;
        if (x1 > cs.w || y1 > cs.h)
            return false;
        const uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(x0) * cs.scaledW) / cs.w);
        const uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(y0) * cs.scaledH) / cs.h);
        const uint32_t sx1 = static_cast<uint32_t>((static_cast<uint64_t>(x1) * cs.scaledW + cs.w - 1u) / cs.w);
        const uint32_t sy1 = static_cast<uint32_t>((static_cast<uint64_t>(y1) * cs.scaledH + cs.h - 1u) / cs.h);
        if (passActive && activeColor == &cs)
            flushVerts(gl);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        gl.UseProgram(progShadowA7);
        gl.BindImageTexture(0, cs.texColor, 0, HGL_FALSE, 0, HGL_READ_WRITE, HGL_RGBA8);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 9, bufShadowTab);
        gl.Uniform4ui(uShRect, rx0, ry0, rx1, ry1);
        gl.Uniform4ui(uShRegion, sx0, sy0, std::min(sx1, cs.scaledW), std::min(sy1, cs.scaledH));
        gl.Uniform2f(uShScale, static_cast<float>(cs.w) / static_cast<float>(cs.scaledW),
                     static_cast<float>(cs.h) / static_cast<float>(cs.scaledH));
        gl.Uniform4ui(uShTexa, ta0 & 0xFFu, ta1 & 0xFFu, aem ? 1u : 0u, (tfx & 0xFFu) | ((va & 0xFFu) << 8));
        { GpuProfScope gp_(*this, gl, 7);
          gl.DispatchCompute((sx1 - sx0 + 7u) / 8u, (sy1 - sy0 + 7u) / 8u, 1u); }
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        cs.vramDirty = true;
        cs.alphaWritten = true;
        ++cs.surfaceGen;
        cs.markDirtyRect(sx0, sy0, std::min(sx1, cs.scaledW), std::min(sy1, cs.scaledH));
        const uint64_t myKey = colorSurfKey(cs.fbp, cs.fbw);
        for (auto &kv : colorSurfaces)
            if (kv.first != myKey && kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.invalidateGpu(false);
        for (auto &kv : depthSurfaces)
            if (kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.gpuValid = false;
        ++statShadowA7;
        return true;
    }

    // haven-local (#20 stage 2): shadow pass 3 on the GPU-resident (scaled) CT32 surface, CT32 rect [x0, x1) x [y0, y1).
    bool shadowClearAlpha7(HavenGL &gl, uint32_t fbpBlock, uint32_t fbw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool clearRgbLow)
    {
        if (!ready || !vramFree || !shadowA7Ok || x1 <= x0 || y1 <= y0)
            return false;
        auto it = colorSurfaces.find(colorSurfKey(fbpBlock, fbw));
        if (it == colorSurfaces.end())
            return false;
        ColorSurface &cs = it->second;
        if (!cs.gpuValid || cs.texColor == 0u || cs.w == 0u || cs.h == 0u || x1 > cs.w || y1 > cs.h)
            return false;
        const uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(x0) * cs.scaledW) / cs.w);
        const uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(y0) * cs.scaledH) / cs.h);
        const uint32_t sx1 = std::min(cs.scaledW, static_cast<uint32_t>((static_cast<uint64_t>(x1) * cs.scaledW) / cs.w));
        const uint32_t sy1 = std::min(cs.scaledH, static_cast<uint32_t>((static_cast<uint64_t>(y1) * cs.scaledH) / cs.h));
        if (sx1 <= sx0 || sy1 <= sy0)
            return true;
        if (passActive && activeColor == &cs)
            flushVerts(gl);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        gl.UseProgram(progShadowAClr);
        gl.BindImageTexture(0, cs.texColor, 0, HGL_FALSE, 0, HGL_READ_WRITE, HGL_RGBA8);
        gl.Uniform4ui(uClrRegion, sx0, sy0, sx1, sy1);
        gl.Uniform1ui(uClrRgb, clearRgbLow ? 1u : 0u);
        { GpuProfScope gp_(*this, gl, 7);
          gl.DispatchCompute((sx1 - sx0 + 7u) / 8u, (sy1 - sy0 + 7u) / 8u, 1u); }
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        cs.vramDirty = true;
        cs.alphaWritten = true;
        ++cs.surfaceGen;
        cs.markDirtyRect(sx0, sy0, std::min(sx1, cs.scaledW), std::min(sy1, cs.scaledH));
        const uint64_t myKey = colorSurfKey(cs.fbp, cs.fbw);
        for (auto &kv : colorSurfaces)
            if (kv.first != myKey && kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.invalidateGpu(false);
        for (auto &kv : depthSurfaces)
            if (kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.gpuValid = false;
        return true;
    }

    ColorSurface *findValidColorSurface(uint32_t fbpBlock, uint32_t fbw, uint32_t psm, uint32_t needW, uint32_t needH)
    {
        (void)needW;
        (void)needH;
        if (!vramFree || (psm != 0x00u && psm != 0x01u))
            return nullptr;
        auto it = colorSurfaces.find(colorSurfKey(fbpBlock, fbw));
        if (it == colorSurfaces.end())
            return nullptr;
        ColorSurface &cs = it->second;
        if (!cs.gpuValid || cs.w == 0u || cs.h == 0u)
            return nullptr;
        return &cs;
    }

    DepthSurface *findValidDepthSurface(uint32_t zbpBlock, uint32_t fbw, uint32_t zpsm)
    {
        if (!vramFree || (zpsm != 0x31u && zpsm != 0x30u))
            return nullptr;
        auto it = depthSurfaces.find(depthSurfKey(zbpBlock, fbw, zpsm));
        if (it == depthSurfaces.end())
            return nullptr;
        DepthSurface &ds = it->second;
        if (!ds.gpuValid || ds.w == 0u || ds.h == 0u)
            return nullptr;
        return &ds;
    }

    DepthSurface *findDepthForColor(const ColorSurface *cs)
    {
        if (!vramFree || !cs)
            return nullptr;
        if (cs->lastDepthKey != 0ull)
        {
            auto it = depthSurfaces.find(cs->lastDepthKey);
            if (it != depthSurfaces.end() && it->second.texDepth != 0u &&
                it->second.scaledW > 0u && it->second.scaledH > 0u)
                return &it->second;
        }
        // Fallback: most recently used depth surface matching this color surface's scaled resolution
        DepthSurface *best = nullptr;
        for (auto &kv : depthSurfaces)
        {
            DepthSurface &ds = kv.second;
            if (ds.texDepth == 0u || ds.scaledW == 0u || ds.scaledH == 0u)
                continue;
            if (ds.scaledW == cs->scaledW && ds.scaledH == cs->scaledH)
            {
                if (!best || (ds.gpuValid && !best->gpuValid) ||
                    (ds.gpuValid == best->gpuValid && ds.lastUsed > best->lastUsed))
                    best = &ds;
            }
        }
        return best;
    }

    bool copyDepthSurfaceDirect(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                                uint32_t srcZbp, uint32_t srcFbw, uint32_t srcZpsm,
                                uint32_t dstZbp, uint32_t dstFbw, uint32_t dstZpsm,
                                uint32_t w, uint32_t h, uint32_t dstPageFirst, uint32_t dstPageCount,
                                float sx0, float sy0, float sx1, float sy1,
                                float dx0, float dy0, float dx1, float dy1)
    {
        if (!ready || !vramFree)
            return false;
        syncInternalScale(gl, bufVram, bufSnap, bufTables);
        DepthSurface *srcDs = findValidDepthSurface(srcZbp, srcFbw, srcZpsm);
        if (!srcDs)
            return false;
        if (passActive && activeDepth == srcDs)
            flushVerts(gl);
        const GLuint srcTex = srcDs->texDepth;
        const float srcScX = static_cast<float>(srcDs->scaledW) / static_cast<float>(srcDs->w);
        const float srcScY = static_cast<float>(srcDs->scaledH) / static_cast<float>(srcDs->h);
        DepthSurface &dstDs = ensureDepthSurface(gl, bufVram, bufSnap, bufTables, dstZbp, dstFbw, dstZpsm, w, h, dstPageFirst, dstPageCount);
        const float dstScX = static_cast<float>(dstDs.scaledW) / static_cast<float>(dstDs.w);
        const float dstScY = static_cast<float>(dstDs.scaledH) / static_cast<float>(dstDs.h);
        const GLint isx0 = std::clamp<GLint>(static_cast<GLint>(std::lround(sx0 * srcScX)), 0, static_cast<GLint>(srcDs->scaledW));
        const GLint isy0 = std::clamp<GLint>(static_cast<GLint>(std::lround(sy0 * srcScY)), 0, static_cast<GLint>(srcDs->scaledH));
        const GLint isx1 = std::clamp<GLint>(static_cast<GLint>(std::lround(sx1 * srcScX)), 0, static_cast<GLint>(srcDs->scaledW));
        const GLint isy1 = std::clamp<GLint>(static_cast<GLint>(std::lround(sy1 * srcScY)), 0, static_cast<GLint>(srcDs->scaledH));
        const GLint idx0 = std::clamp<GLint>(static_cast<GLint>(std::lround(dx0 * dstScX)), 0, static_cast<GLint>(dstDs.scaledW));
        const GLint idy0 = std::clamp<GLint>(static_cast<GLint>(std::lround(dy0 * dstScY)), 0, static_cast<GLint>(dstDs.scaledH));
        const GLint idx1 = std::clamp<GLint>(static_cast<GLint>(std::lround(dx1 * dstScX)), 0, static_cast<GLint>(dstDs.scaledW));
        const GLint idy1 = std::clamp<GLint>(static_cast<GLint>(std::lround(dy1 * dstScY)), 0, static_cast<GLint>(dstDs.scaledH));
        if (idx1 <= idx0 || idy1 <= idy0 || isx1 <= isx0 || isy1 <= isy0)
            return true;
        const GLuint srcFbo = getOrCreateStencilFbo(gl, srcTex);
        const GLuint dstFbo = getOrCreateStencilFbo(gl, dstDs.texDepth);
        gl.BindFramebuffer(HGL_READ_FRAMEBUFFER, srcFbo);
        gl.BindFramebuffer(HGL_DRAW_FRAMEBUFFER, dstFbo);
        gl.Disable(HGL_SCISSOR_TEST);
        gl.BlitFramebuffer(isx0, isy0, isx1, isy1,
                           idx0, idy0, idx1, idy1,
                           HGL_DEPTH_BUFFER_BIT, HGL_NEAREST);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        dstDs.gpuValid = true;
        dstDs.vramDirty = true;
        dstDs.stencilValid = false;
        // Invalidate any overlapping ColorSurface (e.g. fbp=275 color scratch overwritten by Z24 copy)
        // so subsequent CT24/CT32 reads of fbp=275 don't read stale color pixels instead of the new Z data!
        for (auto &kv : colorSurfaces)
            if (kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, dstPageFirst, dstPageCount))
                kv.second.invalidateGpu(true);
        bumpPages(dstPageFirst, dstPageCount);
        return true;
    }

    // haven-local (Bug 3): copy a rect from a scaled Z24 DepthSurface into a scaled CT32 ColorSurface using
    // PS2's Z32 <-> CT32 block swizzle (without invalidating the source DepthSurface in disjoint pages).
    bool lightMaskCopyZ(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                        uint32_t srcZbp, uint32_t srcFbw, uint32_t srcZpsm,
                        uint32_t dstFbp, uint32_t dstFbw, uint32_t w, uint32_t h,
                        uint32_t dstPageFirst, uint32_t dstPageCount,
                        float sx0, float sy0, float sx1, float sy1,
                        uint32_t dx0, uint32_t dy0, uint32_t dx1, uint32_t dy1,
                        uint32_t alphaByte, bool swizzleDst = true, bool swizzleSrc = false)
    {
        if (!ready || !vramFree || !lightMaskOk || dx1 <= dx0 || dy1 <= dy0)
            return false;
        flushLightMaskBatch(gl);
        syncInternalScale(gl, bufVram, bufSnap, bufTables);
        DepthSurface *srcDs = findValidDepthSurface(srcZbp, srcFbw, srcZpsm);
        if (!srcDs)
            return false;
        if (passActive && activeDepth == srcDs)
            flushVerts(gl);
        const GLuint srcTex = srcDs->texDepth;
        const float srcScX = static_cast<float>(srcDs->scaledW) / static_cast<float>(srcDs->w);
        const float srcScY = static_cast<float>(srcDs->scaledH) / static_cast<float>(srcDs->h);
        // Ensure destination ColorSurface without invalidating srcDs (light-mask workspace x>=384 is disjoint from Z copy x<256).
        const bool hadSrcValid = srcDs->gpuValid;
        ColorSurface &cs = ensureColorSurface(gl, bufVram, bufSnap, bufTables, dstFbp, dstFbw, w, h, dstPageFirst, dstPageCount);
        if (hadSrcValid)
            srcDs->gpuValid = true;
        if (passActive && activeColor == &cs)
            flushVerts(gl);
        const uint32_t sdx0 = static_cast<uint32_t>((static_cast<uint64_t>(dx0) * cs.scaledW) / cs.w);
        const uint32_t sdy0 = static_cast<uint32_t>((static_cast<uint64_t>(dy0) * cs.scaledH) / cs.h);
        const uint32_t sdx1 = std::min(cs.scaledW, static_cast<uint32_t>((static_cast<uint64_t>(dx1) * cs.scaledW) / cs.w));
        const uint32_t sdy1 = std::min(cs.scaledH, static_cast<uint32_t>((static_cast<uint64_t>(dy1) * cs.scaledH) / cs.h));
        if (sdx1 <= sdx0 || sdy1 <= sdy0)
            return true;
        GpuProfScope gp_(*this, gl, 3);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);
        gl.UseProgram(progLightZCopy);
        gl.ActiveTexture(HGL_TEXTURE0);
        gl.BindTexture(HGL_TEXTURE_2D, srcTex);
        gl.BindImageTexture(0, cs.texColor, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
        gl.Uniform4ui(uLzDstRegion, sdx0, sdy0, sdx1, sdy1);
        gl.Uniform4f(uLzSrcRect, sx0 * srcScX, sy0 * srcScY, sx1 * srcScX, sy1 * srcScY);
        gl.Uniform4ui(uLzSurfSizes, cs.w, cs.h, cs.scaledW, cs.scaledH);
        gl.Uniform1ui(uLzAlphaByte, (alphaByte & 0xFFu) | (swizzleDst ? 256u : 0u) | (swizzleSrc ? 512u : 0u));
        gl.DispatchCompute((sdx1 - sdx0 + 7u) / 8u, (sdy1 - sdy0 + 7u) / 8u, 1u);
        gl.MemoryBarrier(HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
        cs.gpuValid = true;
        cs.vramDirty = true;
        cs.alphaWritten = true;
        ++cs.surfaceGen;
        if (swizzleDst)
        {
            const uint32_t px0 = (dx0 / 64u) * 64u, py0 = (dy0 / 32u) * 32u;
            const uint32_t px1 = ((dx1 + 63u) / 64u) * 64u, py1 = ((dy1 + 31u) / 32u) * 32u;
            cs.markDirtyRect(static_cast<uint32_t>((static_cast<uint64_t>(px0) * cs.scaledW) / cs.w),
                             static_cast<uint32_t>((static_cast<uint64_t>(py0) * cs.scaledH) / cs.h),
                             static_cast<uint32_t>((static_cast<uint64_t>(px1) * cs.scaledW + cs.w - 1u) / cs.w),
                             static_cast<uint32_t>((static_cast<uint64_t>(py1) * cs.scaledH + cs.h - 1u) / cs.h));
        }
        else
            cs.markDirtyRect(sdx0, sdy0, sdx1, sdy1);
        bumpPages(dstPageFirst, dstPageCount);
        return true;
    }

    void dispatchLmBatch(HavenGL &gl)
    {
        if (lmBatchCount == 0u)
            return;
        const uint32_t count = lmBatchCount;
        lmBatchCount = 0u;
        auto it = colorSurfaces.find(colorSurfKey(lmBatchFbp, lmBatchFbw));
        if (it == colorSurfaces.end() || !it->second.gpuValid || it->second.texColor == 0u)
            return;
        ColorSurface &cs = it->second;
        if (passActive && activeColor == &cs)
            flushVerts(gl);
        GpuProfScope gp_(*this, gl, 4);
        gl.MemoryBarrier(HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        gl.UseProgram(progLightMaskBit);
        gl.BindImageTexture(0, cs.texColor, 0, HGL_FALSE, 0, HGL_READ_WRITE, HGL_RGBA8);
        gl.Uniform4ui(uLmRegion, lmBatchSx0, lmBatchSy0, lmBatchSx1, lmBatchSy1);
        gl.Uniform4ui(uLmSurfSizes, cs.w, cs.h, cs.scaledW, cs.scaledH);
        gl.Uniform1ui(uLmPassCount, count);
        gl.Uniform1uiv(uLmPasses, static_cast<GLsizei>(count * 4u), lmBatchData);
        gl.DispatchCompute((lmBatchSx1 - lmBatchSx0 + 7u) / 8u, (lmBatchSy1 - lmBatchSy0 + 7u) / 8u, 1u);
        gl.MemoryBarrier(HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
    }

    void commitLmCurToBatch(HavenGL &gl)
    {
        if (!lmCurActive)
            return;
        lmCurActive = false;
        if (lmBatchCount > 0u &&
            (lmBatchCount >= kMaxLmBatch ||
             lmBatchFbp != lmCurFbp || lmBatchFbw != lmCurFbw ||
             lmBatchSx0 != lmCurSx0 || lmBatchSy0 != lmCurSy0 ||
             lmBatchSx1 != lmCurSx1 || lmBatchSy1 != lmCurSy1))
        {
            dispatchLmBatch(gl);
        }
        if (lmBatchCount == 0u)
        {
            lmBatchFbp = lmCurFbp;
            lmBatchFbw = lmCurFbw;
            lmBatchSx0 = lmCurSx0;
            lmBatchSy0 = lmCurSy0;
            lmBatchSx1 = lmCurSx1;
            lmBatchSy1 = lmCurSy1;
            lmBatchFbIsZ = (lmCurFlags & 1u) != 0u;
        }
        const uint32_t base = lmBatchCount * 4u;
        lmBatchData[base + 0u] = lmCurRgba;
        lmBatchData[base + 1u] = lmCurFbmsk;
        lmBatchData[base + 2u] = lmCurSpZ;
        lmBatchData[base + 3u] = lmCurFlags;
        ++lmBatchCount;
    }

    void flushLightMaskBatch(HavenGL &gl)
    {
        if (!lmCurActive && lmBatchCount == 0u)
            return;
        commitLmCurToBatch(gl);
        dispatchLmBatch(gl);
    }

    // haven-local (Bug 3): run (or batch) a single-bit / masked Z-tested sprite pass on a shared fbp == zbp scaled CT32 surface.
    bool lightMaskBit(HavenGL &gl, uint32_t fbpBlock, uint32_t fbw,
                      uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                      uint32_t spriteRgba, uint32_t effectiveFbmsk, uint32_t spriteZ,
                      bool fbIsZ, bool zIsZ, bool zIs24, uint32_t ztst)
    {
        if (!ready || !vramFree || !lightMaskOk || x1 <= x0 || y1 <= y0)
            return false;
        auto it = colorSurfaces.find(colorSurfKey(fbpBlock, fbw));
        if (it == colorSurfaces.end())
            return false;
        ColorSurface &cs = it->second;
        if (!cs.gpuValid || cs.texColor == 0u || cs.w == 0u || cs.h == 0u || x1 > cs.w || y1 > cs.h)
            return false;
        const uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(x0) * cs.scaledW) / cs.w);
        const uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(y0) * cs.scaledH) / cs.h);
        const uint32_t sx1 = std::min(cs.scaledW, static_cast<uint32_t>((static_cast<uint64_t>(x1) * cs.scaledW) / cs.w));
        const uint32_t sy1 = std::min(cs.scaledH, static_cast<uint32_t>((static_cast<uint64_t>(y1) * cs.scaledH) / cs.h));
        if (sx1 <= sx0 || sy1 <= sy0)
            return true;

        const uint32_t flags = (fbIsZ ? 1u : 0u) | (zIsZ ? 2u : 0u) | (zIs24 ? 4u : 0u) | ((ztst & 3u) << 3);
        // Merge horizontally adjacent PS2 column strips belonging to the same bit-plane pass.
        if (lmCurActive &&
            lmCurFbp == fbpBlock && lmCurFbw == fbw &&
            lmCurSy0 == sy0 && lmCurSy1 == sy1 &&
            lmCurRgba == spriteRgba && lmCurFbmsk == effectiveFbmsk &&
            lmCurSpZ == spriteZ && lmCurFlags == flags &&
            (sx0 == lmCurSx1 || sx1 == lmCurSx0))
        {
            lmCurSx0 = std::min(lmCurSx0, sx0);
            lmCurSx1 = std::max(lmCurSx1, sx1);
        }
        else
        {
            commitLmCurToBatch(gl);
            lmCurActive = true;
            lmCurFbp = fbpBlock;
            lmCurFbw = fbw;
            lmCurSx0 = sx0;
            lmCurSy0 = sy0;
            lmCurSx1 = sx1;
            lmCurSy1 = sy1;
            lmCurRgba = spriteRgba;
            lmCurFbmsk = effectiveFbmsk;
            lmCurSpZ = spriteZ;
            lmCurFlags = flags;
        }

        cs.vramDirty = true;
        cs.alphaWritten = true;
        ++cs.surfaceGen;
        if (fbIsZ)
        {
            const uint32_t px0 = (x0 / 64u) * 64u, py0 = (y0 / 32u) * 32u;
            const uint32_t px1 = ((x1 + 63u) / 64u) * 64u, py1 = ((y1 + 31u) / 32u) * 32u;
            cs.markDirtyRect(static_cast<uint32_t>((static_cast<uint64_t>(px0) * cs.scaledW) / cs.w),
                             static_cast<uint32_t>((static_cast<uint64_t>(py0) * cs.scaledH) / cs.h),
                             static_cast<uint32_t>((static_cast<uint64_t>(px1) * cs.scaledW + cs.w - 1u) / cs.w),
                             static_cast<uint32_t>((static_cast<uint64_t>(py1) * cs.scaledH + cs.h - 1u) / cs.h));
        }
        else
            cs.markDirtyRect(sx0, sy0, sx1, sy1);
        return true;
    }

    bool copyColorSurfaceRectDirect(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                                    uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy,
                                    uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dx, uint32_t dy,
                                    uint32_t rrw, uint32_t rrh, uint32_t dstPageFirst, uint32_t dstPageCount)
    {
        if (!ready || !vramFree)
            return false;
        if ((spsm != 0x00u && spsm != 0x01u) || (dpsm != 0x00u && dpsm != 0x01u))
            return false;
        syncInternalScale(gl, bufVram, bufSnap, bufTables);
        ColorSurface *srcCs = findValidColorSurface(sbp, sbw, spsm, sx + rrw, sy + rrh);
        if (!srcCs)
            return false;
        if (passActive && activeColor == srcCs)
            flushVerts(gl);
        const GLuint srcTex = srcCs->texColor;
        const uint32_t srcW = srcCs->w, srcH = srcCs->h;
        const uint32_t srcSW = srcCs->scaledW, srcSH = srcCs->scaledH;
        const uint32_t dstW = std::max(dbw * 64u, dx + rrw);
        const uint32_t dstH = std::min<uint32_t>(1024u, dy + rrh);
        ColorSurface &dstCs = ensureColorSurface(gl, bufVram, bufSnap, bufTables, dbp, dbw, dstW, dstH, dstPageFirst, dstPageCount);
        const GLuint srcFbo = getOrCreateFbo(gl, srcTex, 0u);
        const GLuint dstFbo = getOrCreateFbo(gl, dstCs.texColor, 0u);
        const float scX = static_cast<float>(srcSW) / static_cast<float>(std::max(srcW, 1u));
        const float scY = static_cast<float>(srcSH) / static_cast<float>(std::max(srcH, 1u));
        const GLint s0x = static_cast<GLint>(std::floor(static_cast<float>(sx) * scX));
        const GLint s0y = static_cast<GLint>(std::floor(static_cast<float>(sy) * scY));
        const GLint s1x = static_cast<GLint>(std::ceil(static_cast<float>(sx + rrw) * scX));
        const GLint s1y = static_cast<GLint>(std::ceil(static_cast<float>(sy + rrh) * scY));
        const GLint d0x = static_cast<GLint>(std::floor(static_cast<float>(dx) * scX));
        const GLint d0y = static_cast<GLint>(std::floor(static_cast<float>(dy) * scY));
        const GLint d1x = static_cast<GLint>(std::ceil(static_cast<float>(dx + rrw) * scX));
        const GLint d1y = static_cast<GLint>(std::ceil(static_cast<float>(dy + rrh) * scY));
        gl.BindFramebuffer(HGL_READ_FRAMEBUFFER, srcFbo);
        gl.BindFramebuffer(HGL_DRAW_FRAMEBUFFER, dstFbo);
        gl.Disable(HGL_SCISSOR_TEST);
        gl.BlitFramebuffer(s0x, s0y, s1x, s1y, d0x, d0y, d1x, d1y, HGL_COLOR_BUFFER_BIT, HGL_NEAREST);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        dstCs.gpuValid = true;
        dstCs.vramDirty = true;
        dstCs.alphaWritten = (dpsm == 0x00u);
        ++dstCs.surfaceGen;
        dstCs.markAllDirty();
        bumpPages(dstPageFirst, dstPageCount);
        return true;
    }

    ColorSurface &ensureColorSurface(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                                     uint32_t fbp, uint32_t fbw, uint32_t reqW, uint32_t reqH,
                                     uint32_t fpFirst, uint32_t fpCount)
    {
        const uint64_t k = colorSurfKey(fbp, fbw);
        ColorSurface &cs = colorSurfaces[k];
        if (cs.texColor != 0u && cs.w >= reqW && cs.h >= reqH)
        {
            cs.lastUsed = ++surfaceClock;
            return cs;
        }
        if (cs.texColor != 0u)
        {
            if (cs.vramDirty)
                storeColorSurface(gl, bufVram, bufSnap, bufTables, cs);
            purgeFbosForTex(gl, cs.texColor);
            gl.DeleteTextures(1, &cs.texColor);
            cs.texColor = 0;
            if (cs.texRttCopy) { gl.DeleteTextures(1, &cs.texRttCopy); cs.texRttCopy = 0; cs.rttCopyW = cs.rttCopyH = 0; cs.rttCopyGen = 0; }
            if (cs.texPalCopy) { gl.DeleteTextures(1, &cs.texPalCopy); cs.texPalCopy = 0; cs.palCopyW = cs.palCopyH = 0; cs.palCopyGen = 0; }
            cs.gpuValid = false;
        }
        const uint32_t nw = std::max(reqW, cs.w);
        const uint32_t nh = std::max(reqH, cs.h);
        const uint32_t sw = scaleDim(nw, curResScaleX);
        const uint32_t sh = scaleDim(nh, curResScale);
        gl.GenTextures(1, &cs.texColor);
        gl.BindTexture(HGL_TEXTURE_2D, cs.texColor);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(sw), static_cast<GLsizei>(sh));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
        gl.BindTexture(HGL_TEXTURE_2D, 0);
        cs.fbp = fbp; cs.fbw = fbw;
        cs.w = nw; cs.h = nh;
        cs.scaledW = sw; cs.scaledH = sh;
        cs.pageFirst = fpFirst; cs.pageCount = fpCount;
        cs.gpuValid = false;
        cs.vramDirty = false;
        cs.alphaWritten = false;
        cs.lastUsed = ++surfaceClock;
        return cs;
    }

    DepthSurface &ensureDepthSurface(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                                     uint32_t zbp, uint32_t fbw, uint32_t zpsm, uint32_t reqW, uint32_t reqH,
                                     uint32_t dpFirst, uint32_t dpCount)
    {
        const uint64_t k = depthSurfKey(zbp, fbw, zpsm);
        DepthSurface &ds = depthSurfaces[k];
        if (ds.texDepth != 0u && ds.w >= reqW && ds.h >= reqH)
        {
            ds.lastUsed = ++surfaceClock;
            return ds;
        }
        if (ds.texDepth != 0u)
        {
            if (ds.vramDirty)
                storeDepthSurface(gl, bufVram, bufSnap, bufTables, ds);
            purgeFbosForTex(gl, ds.texDepth);
            gl.DeleteTextures(1, &ds.texDepth);
            ds.texDepth = 0;
            ds.gpuValid = false;
        }
        const uint32_t nw = std::max(reqW, ds.w);
        const uint32_t nh = std::max(reqH, ds.h);
        const uint32_t sw = scaleDim(nw, curResScaleX);
        const uint32_t sh = scaleDim(nh, curResScale);
        gl.GenTextures(1, &ds.texDepth);
        gl.BindTexture(HGL_TEXTURE_2D, ds.texDepth);
        gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_DEPTH32F_STENCIL8, static_cast<GLsizei>(sw), static_cast<GLsizei>(sh));
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);
        gl.TexParameteri(HGL_TEXTURE_2D, HGL_DEPTH_STENCIL_TEXTURE_MODE, HGL_DEPTH_COMPONENT);
        gl.BindTexture(HGL_TEXTURE_2D, 0);
        ds.zbp = zbp; ds.fbw = fbw; ds.zpsm = zpsm;
        ds.w = nw; ds.h = nh;
        ds.scaledW = sw; ds.scaledH = sh;
        ds.pageFirst = dpFirst; ds.pageCount = dpCount;
        ds.gpuValid = false;
        ds.vramDirty = false;
        ds.stencilValid = false;
        ds.lastUsed = ++surfaceClock;
        return ds;
    }

    // Direct GPU-resident color clear (no bufVram round-trip!).
    template <typename EnsureVramFn>
    bool clearColorSurfaceDirect(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                                 uint32_t fbp, uint32_t fbw, uint32_t psm,
                                 uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                                 uint32_t maskBits, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                 uint32_t fpFirst, uint32_t fpCount, EnsureVramFn &&ensureVramForPages)
    {
        if (!vramFree || (psm != 0x00u && psm != 0x01u))
            return false;
        const bool isCt24 = (psm == 0x01u);
        if (maskBits != 0u && maskBits != 0xFF000000u && maskBits != 0x00FFFFFFu)
            return false;
        const uint32_t bufW = fbw * 64u;
        if (x1 >= bufW || y1 >= 1024u)
            return false;

        if (passActive)
            flushVerts(gl);
        flushLightMaskBatch(gl);

        const uint32_t reqH = std::min<uint32_t>(1024u, y1 + 1u);
        // Materialize any OTHER dirty surface overlapping this clear's pages first.
        const uint64_t myKey = colorSurfKey(fbp, fbw);
        for (auto &kv : colorSurfaces)
            if (kv.first != myKey && kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, fpFirst, fpCount))
                storeColorSurface(gl, bufVram, bufSnap, bufTables, kv.second);
        for (auto &kv : depthSurfaces)
            if (kv.second.vramDirty && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, fpFirst, fpCount))
                storeDepthSurface(gl, bufVram, bufSnap, bufTables, kv.second);

        ColorSurface &cs = ensureColorSurface(gl, bufVram, bufSnap, bufTables, fbp, fbw, bufW, reqH, fpFirst, fpCount);
        const bool writeRGB = (maskBits != 0x00FFFFFFu);
        const bool writeA = (!isCt24 && maskBits != 0xFF000000u);
        const bool fullCover = (x0 == 0u && y0 == 0u && x1 + 1u >= cs.w && y1 + 1u >= cs.h && writeRGB && writeA);

        if (!cs.gpuValid && !fullCover)
        {
            ensureVramForPages(cs.pageFirst, cs.pageCount);
            GLuint tmpFbo = getOrCreateFbo(gl, cs.texColor, 0u);
            gl.BindFramebuffer(HGL_FRAMEBUFFER, tmpFbo);
            gl.Viewport(0, 0, static_cast<GLsizei>(cs.scaledW), static_cast<GLsizei>(cs.scaledH));
            gl.Disable(HGL_SCISSOR_TEST);
            gl.Disable(HGL_STENCIL_TEST);
            gl.Disable(HGL_BLEND);
            gl.Disable(HGL_CULL_FACE);
            gl.Disable(HGL_DEPTH_TEST);
            gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);
            gl.UseProgram(progLoad);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
            gl.Uniform4ui(uLoadTarget, cs.fbp, 0x00u, cs.fbw, 0u);
            gl.Uniform4ui(uLoadTarget2, 0x31u, cs.w, cs.h, 1u); // loadColor only
            gl.Uniform2f(uLoadScaleInv, static_cast<float>(cs.w) / static_cast<float>(std::max(cs.scaledW, 1u)),
                         static_cast<float>(cs.h) / static_cast<float>(std::max(cs.scaledH, 1u)));
            gl.BindVertexArray(vaoEmpty);
            gl.DrawArrays(HGL_TRIANGLES, 0, 3);
            gl.BindVertexArray(0);
            cs.gpuValid = true;
            ++statRtLoads;
        }
        else if (fullCover)
        {
            cs.gpuValid = true;
        }

        GLuint clrFbo = getOrCreateFbo(gl, cs.texColor, 0u);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, clrFbo);
        gl.Viewport(0, 0, static_cast<GLsizei>(cs.scaledW), static_cast<GLsizei>(cs.scaledH));
        gl.Enable(HGL_SCISSOR_TEST);
        const float clrSx = static_cast<float>(cs.scaledW) / static_cast<float>(std::max(cs.w, 1u));
        const float clrSy = static_cast<float>(cs.scaledH) / static_cast<float>(std::max(cs.h, 1u));
        const GLint cX0 = static_cast<GLint>(std::floor(x0 * clrSx));
        const GLint cY0 = static_cast<GLint>(std::floor(y0 * clrSy));
        const GLint cX1 = static_cast<GLint>(std::ceil((x1 + 1u) * clrSx));
        const GLint cY1 = static_cast<GLint>(std::ceil((y1 + 1u) * clrSy));
        gl.Scissor(cX0, cY0, std::max<GLsizei>(1, cX1 - cX0), std::max<GLsizei>(1, cY1 - cY0));
        gl.ColorMask(writeRGB ? HGL_TRUE : HGL_FALSE, writeRGB ? HGL_TRUE : HGL_FALSE,
                     writeRGB ? HGL_TRUE : HGL_FALSE, writeA ? HGL_TRUE : HGL_FALSE);
        gl.ClearColor(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
        gl.Clear(HGL_COLOR_BUFFER_BIT);
        gl.Disable(HGL_SCISSOR_TEST);
        gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);

        cs.vramDirty = true;
        if (writeA) cs.alphaWritten = true;
        ++cs.surfaceGen;
        cs.markAllDirty();
        if (activeColor == &cs && activeDepth)
            activeDepth->stencilValid = false;

        // Invalidate any OTHER non-dirty surfaces overlapping these pages.
        for (auto &kv : colorSurfaces)
            if (kv.first != myKey && kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.invalidateGpu(false);
        for (auto &kv : depthSurfaces)
            if (kv.second.gpuValid && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, cs.pageFirst, cs.pageCount))
                kv.second.gpuValid = false;
        ++statDirectClears;
        return true;
    }

    // Record a clean full host->local upload on the PC side so normal textures & CLUTs never need bufVram.
    void recordPcUpload(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t w, uint32_t h,
                        uint32_t pageFirst, uint32_t pageCount, const uint8_t *data, size_t bytes)
    {
        if (!vramFree || !data || bytes == 0u || w == 0u || h == 0u)
            return;
        if (dpsm != 0x00u && dpsm != 0x01u && dpsm != 0x02u && dpsm != 0x0Au && dpsm != 0x13u && dpsm != 0x14u)
            return;
        const uint64_t k = pcUploadKey(dbp, dbw, dpsm);
        auto it = pcUploads.find(k);
        if (it != pcUploads.end())
        {
            pcUploadBytes = (pcUploadBytes >= it->second.rawBytes.size()) ? (pcUploadBytes - it->second.rawBytes.size()) : 0ull;
        }
        // Evict oldest if over budget
        while (pcUploadBytes + bytes > kMaxPcUploadBytes && !pcUploads.empty())
        {
            auto oldest = pcUploads.begin();
            for (auto p = pcUploads.begin(); p != pcUploads.end(); ++p)
                if (p->second.lastUsed < oldest->second.lastUsed)
                    oldest = p;
            pcUploadBytes = (pcUploadBytes >= oldest->second.rawBytes.size()) ? (pcUploadBytes - oldest->second.rawBytes.size()) : 0ull;
            pcUploads.erase(oldest);
        }
        PcUploadEntry &e = pcUploads[k];
        e.dbp = dbp; e.dbw = dbw; e.dpsm = dpsm;
        e.w = w; e.h = h;
        e.pageFirst = pageFirst; e.pageCount = pageCount;
        e.contentKey = contentKeyRect(dbp, dbw, dpsm, 0u, 0u, w - 1u, h - 1u, pageFirst, pageCount);
        e.lastUsed = ++surfaceClock;
        e.rawBytes.assign(data, data + bytes);
        pcUploadBytes += bytes;
    }

    static uint32_t cpuRgba5551to8888(uint32_t c)
    {
        return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c >> 15) & 1u) << 31);
    }

    static uint32_t cpuApplyTexa(uint32_t texa, uint32_t psm, uint32_t texel)
    {
        if (psm == 0x00u)
            return texel;
        const uint32_t r = texel & 0xFFu, g = (texel >> 8) & 0xFFu, b = (texel >> 16) & 0xFFu;
        const bool rgbZero = (r == 0u && g == 0u && b == 0u);
        uint32_t a = (texel >> 24) & 0xFFu;
        const uint32_t ta0 = texa & 0xFFu, aem = (texa >> 8) & 1u, ta1 = (texa >> 16) & 0xFFu;
        if (psm == 0x01u)
            a = (aem != 0u && rgbZero) ? 0u : ta0;
        else if (psm == 0x02u || psm == 0x0Au)
            a = (a & 0x80u) != 0u ? ta1 : ((aem != 0u && rgbZero) ? 0u : ta0);
        return (texel & 0x00FFFFFFu) | (a << 24);
    }

    bool tryLoadClutFromPc(uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa, bool fourBit,
                           uint32_t cbpPageFirst, uint32_t cbpPageCount)
    {
        if (!vramFree || csm != 0u)
            return false;
        const bool sixteen = (cpsm == 0x02u || cpsm == 0x0Au);
        const bool thirtyTwo = (cpsm == 0x00u || cpsm == 0x01u);
        if (!sixteen && !thirtyTwo)
            return false;
        const uint32_t reqW = fourBit ? 8u : 16u;
        const uint32_t reqH = fourBit ? 2u : 16u;
        // Partial CLUT writes require existing pcClut to already be valid.
        const bool fullReplace = (!fourBit && csa == 0u);
        if (!fullReplace && !pcClutValid)
            return false;
        auto it = pcUploads.find(pcUploadKey(cbp, 1u, cpsm));
        if (it == pcUploads.end())
            return false;
        const PcUploadEntry &e = it->second;
        if (e.w < reqW || e.h < reqH)
            return false;
        const uint64_t curKey = contentKeyRect(cbp, 1u, cpsm, 0u, 0u, reqW - 1u, reqH - 1u, cbpPageFirst, cbpPageCount);
        // Note: e.contentKey covers e.w x e.h; match if exact dimensions or compute sub-check via contentKey
        if (e.w == reqW && e.h == reqH)
        {
            if (e.contentKey != curKey)
                return false;
        }
        else
        {
            const uint64_t fullKey = contentKeyRect(cbp, 1u, cpsm, 0u, 0u, e.w - 1u, e.h - 1u, e.pageFirst, e.pageCount);
            if (e.contentKey != fullKey)
                return false;
        }

        const uint32_t entryCount = fourBit ? 16u : 256u;
        const uint32_t csaMask = sixteen ? 0x1Fu : 0x0Fu;
        const uint32_t destBase = (csa & csaMask) << 4;
        const bool suffix = (thirtyTwo && !fourBit);
        const uint32_t first = suffix ? destBase : 0u;
        const uint32_t bpp = (cpsm == 0x00u) ? 4u : (cpsm == 0x01u ? 3u : 2u);
        const uint8_t *raw = e.rawBytes.data();
        for (uint32_t entry = first; entry < entryCount; ++entry)
        {
            const uint32_t si = (entry & ~0x18u) | ((entry & 0x08u) << 1) | ((entry & 0x10u) >> 1);
            const uint32_t sx = si & 0x0Fu;
            const uint32_t sy = si >> 4;
            const size_t off = (static_cast<size_t>(sy) * e.w + sx) * bpp;
            if (off + bpp > e.rawBytes.size())
                return false;
            uint32_t val = 0u;
            if (bpp == 4u)
                std::memcpy(&val, raw + off, 4);
            else if (bpp == 3u)
                val = static_cast<uint32_t>(raw[off]) | (static_cast<uint32_t>(raw[off + 1]) << 8) | (static_cast<uint32_t>(raw[off + 2]) << 16);
            else
                val = static_cast<uint32_t>(raw[off]) | (static_cast<uint32_t>(raw[off + 1]) << 8);
            const uint32_t dest = (suffix ? entry : destBase + entry) & (sixteen ? 0x1FFu : 0x0FFu);
            if (sixteen)
                pcClut[dest] = val & 0xFFFFu;
            else
            {
                pcClut[dest] = val & 0xFFFFu;
                pcClut[dest + 256u] = val >> 16;
            }
        }
        pcClutValid = true;
        gpuClutDirty = true;
        ++statPcClut;
        return true;
    }

    bool tryDecodePcUpload(HavenGL &gl, GLuint texId, const GSDrawState &state, uint32_t texa,
                           uint64_t curTexKey, uint32_t texPageFirst, uint32_t texPageCount)
    {
        if (!vramFree)
            return false;
        const auto &tex = state.context.tex0;
        const uint32_t tpsm = tex.psm;
        const bool isT4 = (tpsm == 0x14u);
        const bool isT8 = (tpsm == 0x13u);
        const bool indexed = isT4 || isT8;
        if (!indexed && tpsm != 0x00u && tpsm != 0x01u && tpsm != 0x02u && tpsm != 0x0Au)
            return false;
        if (indexed && !pcClutValid)
            return false;
        const uint32_t texW = state.textureWidth, texH = state.textureHeight;
        auto it = pcUploads.find(pcUploadKey(tex.tbp0, std::max<uint32_t>(tex.tbw, 1u), tpsm));
        if (it == pcUploads.end())
            return false;
        PcUploadEntry &e = it->second;
        if (e.w < texW || e.h < texH)
            return false;
        if (e.w == texW && e.h == texH)
        {
            if (e.contentKey != curTexKey)
                return false;
        }
        else
        {
            const uint64_t fullKey = contentKeyRect(e.dbp, e.dbw, e.dpsm, 0u, 0u, e.w - 1u, e.h - 1u, e.pageFirst, e.pageCount);
            if (e.contentKey != fullKey)
                return false;
        }
        e.lastUsed = ++surfaceClock;

        static thread_local std::vector<uint32_t> rgba;
        rgba.resize(static_cast<size_t>(texW) * texH);
        const uint8_t *raw = e.rawBytes.data();

        if (indexed)
        {
            // Precompute 16- or 256-entry decoded RGBA lookup table
            uint32_t lut[256];
            const uint32_t cpsm = tex.cpsm, csm = tex.csm, csa = tex.csa;
            const bool sixteen = (cpsm == 0x02u || cpsm == 0x0Au);
            const uint32_t csaMask = sixteen ? 0x1Fu : 0x0Fu;
            const uint32_t clutBase = (csa & csaMask) << 4;
            const uint32_t nEntries = isT4 ? 16u : 256u;
            for (uint32_t idx = 0u; idx < nEntries; ++idx)
            {
                uint32_t ci = (clutBase + idx) & (sixteen ? 0x1FFu : 0x0FFu);
                if (!sixteen && csm == 0u && isT8)
                {
                    const uint32_t block = std::min<uint32_t>((idx & 0xF0u) + clutBase, 240u);
                    ci = block + (idx & 0x0Fu);
                }
                if (cpsm == 0x00u)
                    lut[idx] = cpuApplyTexa(texa, 0x00u, (pcClut[ci] & 0xFFFFu) | ((pcClut[ci + 256u] & 0xFFFFu) << 16));
                else if (cpsm == 0x01u)
                    lut[idx] = cpuApplyTexa(texa, 0x01u, ((pcClut[ci] & 0xFFFFu) | ((pcClut[ci + 256u] & 0xFFFFu) << 16)) & 0x00FFFFFFu);
                else if (sixteen)
                    lut[idx] = cpuApplyTexa(texa, cpsm, cpuRgba5551to8888(pcClut[ci] & 0xFFFFu));
                else
                    lut[idx] = 0xFFFF00FFu;
            }
            if (isT8)
            {
                for (uint32_t y = 0u; y < texH; ++y)
                {
                    const uint8_t *row = raw + static_cast<size_t>(y) * e.w;
                    uint32_t *dst = rgba.data() + static_cast<size_t>(y) * texW;
                    uint32_t x = 0u;
                    for (; x + 4u <= texW; x += 4u)
                    {
                        dst[x + 0u] = lut[row[x + 0u]];
                        dst[x + 1u] = lut[row[x + 1u]];
                        dst[x + 2u] = lut[row[x + 2u]];
                        dst[x + 3u] = lut[row[x + 3u]];
                    }
                    for (; x < texW; ++x)
                        dst[x] = lut[row[x]];
                }
            }
            else // T4 (2 pixels per byte)
            {
                for (uint32_t y = 0u; y < texH; ++y)
                {
                    uint32_t *dst = rgba.data() + static_cast<size_t>(y) * texW;
                    const size_t rowPx = static_cast<size_t>(y) * e.w;
                    if ((rowPx & 1u) == 0u)
                    {
                        const uint8_t *src = raw + (rowPx >> 1);
                        const uint32_t pairs = texW >> 1;
                        for (uint32_t p = 0u; p < pairs; ++p)
                        {
                            const uint8_t b = src[p];
                            dst[p * 2u + 0u] = lut[b & 0x0Fu];
                            dst[p * 2u + 1u] = lut[b >> 4];
                        }
                        if (texW & 1u)
                            dst[texW - 1u] = lut[src[pairs] & 0x0Fu];
                    }
                    else
                    {
                        for (uint32_t x = 0u; x < texW; ++x)
                        {
                            const size_t pi = rowPx + x;
                            const uint8_t nib = (raw[pi >> 1] >> ((pi & 1u) * 4u)) & 0x0Fu;
                            dst[x] = lut[nib];
                        }
                    }
                }
            }
        }
        else if (tpsm == 0x00u) // CT32
        {
            if (e.w == texW)
                std::memcpy(rgba.data(), raw, static_cast<size_t>(texW) * texH * 4u);
            else
                for (uint32_t y = 0u; y < texH; ++y)
                    std::memcpy(rgba.data() + static_cast<size_t>(y) * texW, raw + static_cast<size_t>(y) * e.w * 4u, texW * 4u);
        }
        else if (tpsm == 0x01u) // CT24
        {
            for (uint32_t y = 0u; y < texH; ++y)
            {
                const uint8_t *row = raw + static_cast<size_t>(y) * e.w * 3u;
                uint32_t *dst = rgba.data() + static_cast<size_t>(y) * texW;
                for (uint32_t x = 0u; x < texW; ++x)
                {
                    const uint32_t c = static_cast<uint32_t>(row[x * 3u]) |
                                       (static_cast<uint32_t>(row[x * 3u + 1u]) << 8) |
                                       (static_cast<uint32_t>(row[x * 3u + 2u]) << 16);
                    dst[x] = cpuApplyTexa(texa, 0x01u, c);
                }
            }
        }
        else // CT16 / CT16S
        {
            for (uint32_t y = 0u; y < texH; ++y)
            {
                const uint8_t *row = raw + static_cast<size_t>(y) * e.w * 2u;
                uint32_t *dst = rgba.data() + static_cast<size_t>(y) * texW;
                for (uint32_t x = 0u; x < texW; ++x)
                {
                    const uint32_t c = static_cast<uint32_t>(row[x * 2u]) | (static_cast<uint32_t>(row[x * 2u + 1u]) << 8);
                    dst[x] = cpuApplyTexa(texa, tpsm, cpuRgba5551to8888(c));
                }
            }
        }

        gl.BindTexture(HGL_TEXTURE_2D, texId);
        gl.TexSubImage2D(HGL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(texW), static_cast<GLsizei>(texH),
                         HGL_RGBA, HGL_UNSIGNED_BYTE, rgba.data());
        ++statPcTexDec;
        (void)texPageFirst; (void)texPageCount;
        return true;
    }

    bool spanOverlapsActive(uint32_t first, uint32_t count) const
    {
        if (!passActive || count == 0u)
            return false;
        return pagesOverlap(framePageFirst, framePageCount, first, count) ||
               pagesOverlap(depthPageFirst, depthPageCount, first, count);
    }

    void onClutLoaded(uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa, bool fourBit,
                      uint32_t cbw, uint32_t maxX, uint32_t maxY, uint32_t cbpPageFirst, uint32_t cbpPageCount)
    {
        lastClutCbp = cbp;
        lastClutCpsm = cpsm;
        lastClutCsm = csm;
        lastClutCsa = csa;
        lastClutCacheable = (csm == 0u && csa == 0u);
        if (csm == 0u)
        {
            const uint32_t cx1 = fourBit ? 7u : 15u;
            const uint32_t cy1 = fourBit ? 1u : 15u;
            lastClutGen = contentKeyRect(cbp, 1u, cpsm, 0u, 0u, cx1, cy1, cbpPageFirst, cbpPageCount);
        }
        else
        {
            lastClutGen = contentKeyRect(cbp, cbw, cpsm, 0u, 0u, maxX, maxY, cbpPageFirst, cbpPageCount);
        }
        ++clutEpoch;
        ++vramEpoch;
    }

    // Large textures (scaled render-target copies: up to ~10k x 1.5k at 4K / ultrawide) must not pile up in
    // the pool: it is capped by count only, so a few hundred MB per size used to stay in VRAM forever.
    static constexpr uint64_t kLargePoolPx = 1ull << 20;   // > 1 Mpx = larger than anything prewarmPool makes
    static constexpr size_t kMaxLargePoolPerSize = 8u;     // haven-local (Bug 4): enough for per-frame RTT reuse without churn

    // haven-local (Bug 4): retire superseded RTT copies immediately so dead surfaceGen snapshots
    // don't pile up to 256 MB in texCache and trigger constant large-texture eviction/reallocation.
    void retireSupersededRtt(HavenGL &gl, uint64_t slotKey, const HavenNativeGlNS::TexCacheKey &newKey)
    {
        auto it = rttLatestKey.find(slotKey);
        if (it != rttLatestKey.end() && !(it->second == newKey))
        {
            auto cit = texCache.find(it->second);
            if (cit != texCache.end())
            {
                if (passActive && !verts.empty())
                    flushVerts(gl);
                const uint64_t bytes = static_cast<uint64_t>(cit->second.w) * cit->second.h * 4ull;
                texCacheBytes = (texCacheBytes >= bytes) ? (texCacheBytes - bytes) : 0ull;
                if (cit->second.tex)
                {
                    RetiredBatch rb{};
                    rb.texs.emplace_back(cit->second.tex, cit->second.w, cit->second.h);
                    rb.fence = gl.FenceSync(HGL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
                    gl.Flush();
                    retiredBatches.push_back(std::move(rb));
                }
                texCache.erase(cit);
            }
        }
        rttLatestKey[slotKey] = newKey;
        pollRetiredPool(gl);
    }

    void returnToPool(HavenGL &gl, GLuint tex, uint32_t w, uint32_t h)
    {
        const uint64_t szKey = (static_cast<uint64_t>(w) << 32) | h;
        const bool large = static_cast<uint64_t>(w) * h > kLargePoolPx;
        auto &vec = readyPool[szKey];
        if (readyPoolCount < kMaxPoolTex && (!large || vec.size() < kMaxLargePoolPerSize))
        {
            vec.push_back(tex);
            ++readyPoolCount;
        }
        else
        {
            mipsValid.erase(tex);
            gl.DeleteTextures(1, &tex);
            ++statPoolDel;
        }
    }

    // Called with the GPU idle (after glFinish): drop every large pooled / retired texture (old sizes).
    void releaseLargePooled(HavenGL &gl)
    {
        for (auto &rb : retiredBatches)
        {
            if (rb.fence) gl.DeleteSync(rb.fence);
            for (const auto &[tex, w, h] : rb.texs)
            {
                if (!tex) continue;
                if (static_cast<uint64_t>(w) * h > kLargePoolPx) { gl.DeleteTextures(1, &tex); ++statPoolDel; }
                else returnToPool(gl, tex, w, h);
            }
        }
        retiredBatches.clear();
        for (auto it = readyPool.begin(); it != readyPool.end();)
        {
            const uint64_t w = it->first >> 32, h = it->first & 0xFFFFFFFFull;
            if (w * h > kLargePoolPx)
            {
                if (!it->second.empty())
                    gl.DeleteTextures(static_cast<GLsizei>(it->second.size()), it->second.data());
                readyPoolCount -= std::min(readyPoolCount, it->second.size());
                it = readyPool.erase(it);
            }
            else
                ++it;
        }
    }

    void pollRetiredPool(HavenGL &gl)
    {
        while (!retiredBatches.empty())
        {
            auto &front = retiredBatches.front();
            const GLenum st = gl.ClientWaitSync(front.fence, 0u, 0ull); // non-blocking zero-timeout poll
            if (st != HGL_ALREADY_SIGNALED && st != HGL_CONDITION_SATISFIED)
                break;
            gl.DeleteSync(front.fence);
            for (const auto &[tex, w, h] : front.texs)
                returnToPool(gl, tex, w, h);
            retiredBatches.pop_front();
        }
    }

    // haven-local: move up to 64 of the least recently used cached textures of size w x h back into the ready
    // pool. Only textures not used for the last ~64k texture lookups (many frames: the GPU finished with them
    // long ago) are taken, so no fence wait or driver allocation is needed.
    uint64_t statReclaimed = 0;
    void reclaimLruSameSize(HavenGL &gl, uint32_t w, uint32_t h)
    {
        constexpr uint64_t kSafeAge = 65536u;
        if (texClock <= kSafeAge)
            return;
        const uint64_t safeBefore = texClock - kSafeAge;
        std::vector<std::pair<uint64_t, decltype(texCache)::iterator>> cand;
        for (auto p = texCache.begin(); p != texCache.end(); ++p)
            if (p->second.w == w && p->second.h == h && p->second.tex != 0u && p->second.lastUsed < safeBefore)
                cand.emplace_back(p->second.lastUsed, p);
        if (cand.empty())
            return;
        constexpr size_t kTake = 64u;
        if (cand.size() > kTake)
        {
            std::nth_element(cand.begin(), cand.begin() + kTake, cand.end(),
                             [](const auto &a, const auto &b) { return a.first < b.first; });
            cand.resize(kTake);
        }
        if (passActive && !verts.empty())
            flushVerts(gl);
        ++cacheEvictEpoch; // the L1 table points at cache entries
        const uint64_t szKey = (static_cast<uint64_t>(w) << 32) | h;
        auto &vec = readyPool[szKey];
        for (auto &c : cand)
        {
            const uint64_t bytes = static_cast<uint64_t>(w) * h * 4ull;
            texCacheBytes = (texCacheBytes >= bytes) ? (texCacheBytes - bytes) : 0ull;
            vec.push_back(c.second->second.tex);
            ++readyPoolCount;
            texCache.erase(c.second);
            ++statReclaimed;
        }
    }

    GLuint acquirePooledTex(HavenGL &gl, uint32_t w, uint32_t h)
    {
        if (texCache.empty())
            texCacheBytes = 0ull;
        // Batched LRU eviction into a fence-gated non-blocking pool (avoids per-miss flushVerts + glDeleteTextures/glTexStorage2D stalls)
        if (!texCache.empty() && (texCache.size() >= kMaxTexCache || texCacheBytes >= kMaxTexCacheBytes))
        {
            GlTimer tEv_(tmTex[2]);
            ++statEvicts;
            flushVerts(gl);
            ++cacheEvictEpoch;
            std::vector<std::pair<uint64_t, decltype(texCache)::iterator>> items;
            items.reserve(texCache.size());
            for (auto p = texCache.begin(); p != texCache.end(); ++p)
                items.emplace_back(p->second.lastUsed, p);
            const uint64_t targetBytes = (kMaxTexCacheBytes * 3ull) / 4ull;
            const size_t minEvict = std::min(kEvictBatch, items.size());
            if (texCacheBytes >= kMaxTexCacheBytes)
            {
                std::sort(items.begin(), items.end(),
                          [](const auto &a, const auto &b) { return a.first < b.first; });
            }
            else
            {
                std::nth_element(items.begin(), items.begin() + minEvict, items.end(),
                                 [](const auto &a, const auto &b) { return a.first < b.first; });
            }
            RetiredBatch rb{};
            rb.texs.reserve(minEvict);
            for (size_t i = 0; i < items.size(); ++i)
            {
                if (i >= minEvict && texCacheBytes <= targetBytes)
                    break;
                auto vit = items[i].second;
                const uint64_t bytes = static_cast<uint64_t>(vit->second.w) * vit->second.h * 4ull;
                texCacheBytes = (texCacheBytes >= bytes) ? (texCacheBytes - bytes) : 0ull;
                if (vit->second.tex)
                    rb.texs.emplace_back(vit->second.tex, vit->second.w, vit->second.h);
                texCache.erase(vit);
            }
            if (texCache.empty())
                texCacheBytes = 0ull;
            if (!rb.texs.empty())
            {
                rb.fence = gl.FenceSync(HGL_SYNC_GPU_COMMANDS_COMPLETE, 0u);
                gl.Flush();
                retiredBatches.push_back(std::move(rb));
            }
        }

        pollRetiredPool(gl);

        GLuint texId = 0;
        const uint64_t szKey = (static_cast<uint64_t>(w) << 32) | h;
        {
            // haven-local: creating textures mid-frame blocks the NVIDIA driver for tens of ms per batch
            // (texMs alloc 300-440 ms/s in the max-settings throne-room cutscene). Once the cache is big, take
            // back long-unused cached textures of the same size instead of allocating new ones.
            auto pit0 = readyPool.find(szKey);
            if ((pit0 == readyPool.end() || pit0->second.empty()) &&
                static_cast<uint64_t>(w) * h <= kLargePoolPx && texCache.size() >= 2048u)
                reclaimLruSameSize(gl, w, h);
        }
        auto pit = readyPool.find(szKey);
        if (pit != readyPool.end() && !pit->second.empty())
        {
            texId = pit->second.back();
            pit->second.pop_back();
            --readyPoolCount;
            ++statPoolReuse;
            mipsValid.erase(texId);
        }
        else
        {
            GlTimer tPa_(tmTex[3]);
            const uint64_t px = static_cast<uint64_t>(w) * h;
            // haven-local: each texture created mid-frame costs ~1 ms on NVIDIA (measured), so keep batches small;
            // reclaimLruSameSize() above avoids most of these allocations once the cache is warm.
            const uint32_t batchN = (px <= 16384u) ? 16u : (px <= 65536u ? 8u : (px <= kLargePoolPx ? 2u : 1u));
            const GLsizei levels = mipStorageOn ? calcMipLevels(w, h) : 1;
            GLuint ids[128];
            gl.GenTextures(static_cast<GLsizei>(batchN), ids);
            for (uint32_t i = 0; i < batchN; ++i)
            {
                gl.BindTexture(HGL_TEXTURE_2D, ids[i]);
                gl.TexStorage2D(HGL_TEXTURE_2D, levels, HGL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
            }
            ++statPoolAllocs;
            lastAllocW = w; lastAllocH = h;
            texId = ids[0];
            auto &vec = readyPool[szKey];
            for (uint32_t i = 1; i < batchN; ++i)
            {
                vec.push_back(ids[i]);
                ++readyPoolCount;
            }
        }
        return texId;
    }

    // Decode or fetch cached GL_TEXTURE_2D for the given texture + CLUT state.
    template <typename EnsureVramFn>
    GLuint getOrDecodeTexture(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables, GLuint bufClut,
                              const GSDrawState &state, uint32_t &clutSlotRef,
                              uint32_t texPageFirst, uint32_t texPageCount, EnsureVramFn &&ensureVramForTex,
                              bool *outScaledRtt = nullptr,
                              const uint32_t *needUvRectScaled = nullptr,
                              bool allowDirectRtt = false,
                              float *outUvScaleX = nullptr,
                              float *outUvScaleY = nullptr)
    {
        if (outScaledRtt) *outScaledRtt = false;
        if (outUvScaleX) *outUvScaleX = 1.0f;
        if (outUvScaleY) *outUvScaleY = 1.0f;
        flushLightMaskBatch(gl);
        GlTimer glTimer_(tmGl[3]);
        const auto &tex = state.context.tex0;
        const bool indexed = (tex.psm == 0x14u || tex.psm == 0x24u || tex.psm == 0x2Cu || tex.psm == 0x13u || tex.psm == 0x1Bu);
        const uint32_t texa = state.texa.ta0 | (state.texa.aem ? 0x100u : 0u) | (static_cast<uint32_t>(state.texa.ta1) << 16);

        // 0. haven-local (#20 stage 2 / Bug 4b): T8H (alpha byte as palette index) read straight from a scaled CT32 target
        //    into a dedicated per-ColorSurface texture (reused in-place via memory barrier: 0 allocs/deletes/evicts!).
        if (vramFree && tex.psm == 0x1Bu && progRttPal != 0u)
        {
            if (ColorSurface *rtt = findValidColorSurface(tex.tbp0, std::max<uint32_t>(tex.tbw, 1u), 0x00u,
                                                          state.textureWidth, state.textureHeight))
            {
                ensureVramForTex(texPageFirst, texPageCount, true); // CLUT -> GPU (bufClut slot)
                const bool palCacheable = lastClutCacheable && tex.csm == 0u && tex.csa == 0u;
                const uint32_t outW = scaleDim(state.textureWidth, curResScaleX);
                const uint32_t outH = scaleDim(state.textureHeight, curResScale);
                const uint32_t clutMeta = (tex.cpsm & 0xFFu) | (static_cast<uint32_t>(tex.csm) << 8) | (static_cast<uint32_t>(tex.csa) << 16);
                if (outScaledRtt && (outW != state.textureWidth || outH != state.textureHeight))
                    *outScaledRtt = true;
                if (rtt->texPalCopy == 0u || rtt->palCopyW != outW || rtt->palCopyH != outH)
                {
                    if (passActive && !verts.empty())
                        flushVerts(gl);
                    if (rtt->texPalCopy != 0u)
                    {
                        gl.Finish();
                        gl.DeleteTextures(1, &rtt->texPalCopy);
                    }
                    gl.GenTextures(1, &rtt->texPalCopy);
                    gl.BindTexture(HGL_TEXTURE_2D, rtt->texPalCopy);
                    gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(outW), static_cast<GLsizei>(outH));
                    gl.BindTexture(HGL_TEXTURE_2D, 0);
                    rtt->palCopyW = outW;
                    rtt->palCopyH = outH;
                    rtt->palCopyGen = 0ull;
                    rtt->palValidX0 = rtt->palValidY0 = rtt->palValidX1 = rtt->palValidY1 = 0u;
                    ++statPoolAllocs;
                    lastAllocW = outW; lastAllocH = outH;
                }
                const uint32_t nx0 = needUvRectScaled ? std::min(needUvRectScaled[0], outW) : 0u;
                const uint32_t ny0 = needUvRectScaled ? std::min(needUvRectScaled[1], outH) : 0u;
                const uint32_t nx1 = needUvRectScaled ? std::min(needUvRectScaled[2], outW) : outW;
                const uint32_t ny1 = needUvRectScaled ? std::min(needUvRectScaled[3], outH) : outH;
                const bool metaSame = (rtt->palCopyGen == rtt->surfaceGen && palCacheable &&
                                       rtt->palCopyClutGen == lastClutGen && rtt->palCopyClutMeta == clutMeta &&
                                       rtt->palCopyTexa == texa);
                if (metaSame &&
                    nx0 >= rtt->palValidX0 && ny0 >= rtt->palValidY0 &&
                    nx1 <= rtt->palValidX1 && ny1 <= rtt->palValidY1)
                {
                    ++statTexHits;
                    return rtt->texPalCopy;
                }
                ++statTexMisses;
                if (passActive && !verts.empty())
                    flushVerts(gl);
                gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT |
                                 HGL_SHADER_STORAGE_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                gl.UseProgram(progRttPal);
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.BindTexture(HGL_TEXTURE_2D, rtt->texColor);
                gl.BindImageTexture(0, rtt->texPalCopy, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
                gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 3, bufClut);
                uint32_t rx0 = nx0, ry0 = ny0, rx1 = nx1, ry1 = ny1;
                if (!metaSame)
                {
                    // Union surface dirty box (e.g. from lightMaskBit, padded for bilinear) with the draw's UV rect
                    // so all subsequent triangles of the same light-fan hit the cache in ONE dispatch!
                    const uint32_t dx0 = std::min(rtt->palDirtyX0, outW);
                    const uint32_t dy0 = std::min(rtt->palDirtyY0, outH);
                    const uint32_t dx1 = std::min(rtt->palDirtyX1, outW);
                    const uint32_t dy1 = std::min(rtt->palDirtyY1, outH);
                    if (needUvRectScaled && dx1 > dx0 && dy1 > dy0)
                    {
                        const uint32_t padX = std::max(2u, static_cast<uint32_t>(std::ceil(2.0f * curResScaleX)));
                        const uint32_t padY = std::max(2u, static_cast<uint32_t>(std::ceil(2.0f * curResScale)));
                        rx0 = std::min(nx0, (dx0 > padX) ? (dx0 - padX) : 0u);
                        ry0 = std::min(ny0, (dy0 > padY) ? (dy0 - padY) : 0u);
                        rx1 = std::min(outW, std::max(nx1, dx1 + padX));
                        ry1 = std::min(outH, std::max(ny1, dy1 + padY));
                    }
                    rtt->palValidX0 = rx0; rtt->palValidY0 = ry0;
                    rtt->palValidX1 = rx1; rtt->palValidY1 = ry1;
                }
                else
                {
                    if (rtt->palValidX1 <= rtt->palValidX0)
                    {
                        rtt->palValidX0 = rx0; rtt->palValidY0 = ry0;
                        rtt->palValidX1 = rx1; rtt->palValidY1 = ry1;
                    }
                    else
                    {
                        rtt->palValidX0 = std::min(rtt->palValidX0, rx0);
                        rtt->palValidY0 = std::min(rtt->palValidY0, ry0);
                        rtt->palValidX1 = std::max(rtt->palValidX1, rx1);
                        rtt->palValidY1 = std::max(rtt->palValidY1, ry1);
                    }
                }
                if (rx1 > rx0 && ry1 > ry0)
                {
                    GpuProfScope gp_(*this, gl, 1);
                    gl.Uniform4ui(uPalA, outW, outH, texa, clutSlotRef);
                    gl.Uniform4ui(uPalB, tex.cpsm, tex.csm, tex.csa, tex.psm);
                    gl.Uniform4ui(uPalRegion, rx0, ry0, rx1, ry1);
                    gl.DispatchCompute((rx1 - rx0 + 7u) / 8u, (ry1 - ry0 + 7u) / 8u, 1u);
                }
                gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT);
                rtt->palCopyGen = rtt->surfaceGen;
                rtt->palCopyClutGen = palCacheable ? lastClutGen : 0ull;
                rtt->palCopyClutMeta = clutMeta;
                rtt->palCopyTexa = texa;
                rtt->palDirtyX0 = rtt->palDirtyY0 = rtt->palDirtyX1 = rtt->palDirtyY1 = 0u;
                ++statRttPal;
                return rtt->texPalCopy;
            }
        }

        // 1. Direct GPU-resident Render-to-Texture (RTT) fast path (Bug 4b):
        //    When CT32 (applyTexa is a no-op), not self-aliasing, and caller accepts UV rescaling,
        //    sample rtt->texColor directly with ZERO compute copy!
        if (vramFree && !indexed)
        {
            if (ColorSurface *rtt = findValidColorSurface(tex.tbp0, std::max<uint32_t>(tex.tbw, 1u), tex.psm,
                                                          state.textureWidth, state.textureHeight))
            {
                const uint32_t outW = scaleDim(state.textureWidth, curResScaleX);
                const uint32_t outH = scaleDim(state.textureHeight, curResScale);
                if (outScaledRtt && (outW != state.textureWidth || outH != state.textureHeight))
                    *outScaledRtt = true;
                const bool directUOk = ((state.context.clamp & 3u) != 0u) || !needUvRectScaled || (needUvRectScaled[2] <= rtt->scaledW);
                const bool directVOk = (((state.context.clamp >> 2) & 3u) != 0u) || !needUvRectScaled || (needUvRectScaled[3] <= rtt->scaledH);
                if (allowDirectRtt && directUOk && directVOk && tex.psm == 0x00u && rtt->texColor != 0u &&
                    rtt != activeColor && outUvScaleX && outUvScaleY &&
                    rtt->scaledW > 0u && rtt->scaledH > 0u)
                {
                    *outUvScaleX = static_cast<float>(outW) / static_cast<float>(rtt->scaledW);
                    *outUvScaleY = static_cast<float>(outH) / static_cast<float>(rtt->scaledH);
                    ++statTexHits;
                    return rtt->texColor;
                }
                if (rtt->texRttCopy == 0u || rtt->rttCopyW != outW || rtt->rttCopyH != outH)
                {
                    if (passActive && !verts.empty())
                        flushVerts(gl);
                    if (rtt->texRttCopy != 0u)
                    {
                        gl.Finish();
                        gl.DeleteTextures(1, &rtt->texRttCopy);
                    }
                    gl.GenTextures(1, &rtt->texRttCopy);
                    gl.BindTexture(HGL_TEXTURE_2D, rtt->texRttCopy);
                    gl.TexStorage2D(HGL_TEXTURE_2D, 1, HGL_RGBA8, static_cast<GLsizei>(outW), static_cast<GLsizei>(outH));
                    gl.BindTexture(HGL_TEXTURE_2D, 0);
                    rtt->rttCopyW = outW;
                    rtt->rttCopyH = outH;
                    rtt->rttCopyGen = 0ull;
                    ++statPoolAllocs;
                    lastAllocW = outW; lastAllocH = outH;
                }
                if (rtt->rttCopyGen == rtt->surfaceGen && rtt->rttCopyPsm == tex.psm && rtt->rttCopyTexa == texa)
                {
                    ++statTexHits;
                    return rtt->texRttCopy;
                }
                ++statTexMisses;
                if (passActive && !verts.empty())
                    flushVerts(gl);
                gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                gl.UseProgram(progCopyRtTex);
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.BindTexture(HGL_TEXTURE_2D, rtt->texColor);
                gl.BindImageTexture(0, rtt->texRttCopy, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
                const bool fullRtt = (rtt->rttCopyGen == 0ull || rtt->rttCopyPsm != tex.psm ||
                                      rtt->rttCopyTexa != texa || rtt->rttDirtyX1 <= rtt->rttDirtyX0);
                const uint32_t capW = std::min(outW, rtt->scaledW);
                const uint32_t capH = std::min(outH, rtt->scaledH);
                const uint32_t rx0 = fullRtt ? 0u : std::min(rtt->rttDirtyX0, capW);
                const uint32_t ry0 = fullRtt ? 0u : std::min(rtt->rttDirtyY0, capH);
                const uint32_t rx1 = fullRtt ? outW : std::min(rtt->rttDirtyX1, capW);
                const uint32_t ry1 = fullRtt ? outH : std::min(rtt->rttDirtyY1, capH);
                if (rx1 > rx0 && ry1 > ry0)
                {
                    GpuProfScope gp_(*this, gl, 2);
                    gl.Uniform4ui(uCopyRt, outW, outH, tex.psm, texa);
                    gl.Uniform2f(uCopyScale, 1.0f, 1.0f);
                    gl.Uniform4ui(uCopyRegion, rx0, ry0, rx1, ry1);
                    gl.DispatchCompute((rx1 - rx0 + 7u) / 8u, (ry1 - ry0 + 7u) / 8u, 1u);
                }
                gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT);
                rtt->rttCopyGen = rtt->surfaceGen;
                rtt->rttCopyPsm = tex.psm;
                rtt->rttCopyTexa = texa;
                rtt->rttDirtyX0 = rtt->rttDirtyY0 = rtt->rttDirtyX1 = rtt->rttDirtyY1 = 0u;
                ++statRttDirect;
                return rtt->texRttCopy;
            }
            // If a dirty surface overlaps these texture pages with a different layout/format, materialize it first.
            if (hasDirtySurfaceOnPages(texPageFirst, texPageCount))
                materializePages(gl, bufVram, bufSnap, bufTables, texPageFirst, texPageCount);
        }
        else if (vramFree && hasDirtySurfaceOnPages(texPageFirst, texPageCount))
        {
            materializePages(gl, bufVram, bufSnap, bufTables, texPageFirst, texPageCount);
        }

        // Fast 4096-entry direct-mapped L1 cache validated by maxPageGen(1..8 pages) + CLUT content generation.
        // Keying on (lastClutCbp, lastClutGen) instead of (clutSlot, clutEpoch) avoids thrashing on LoadClut.
        const bool clutCacheable = indexed && lastClutCacheable && tex.csm == 0u && tex.csa == 0u;
        const uint64_t fKeyLo = (static_cast<uint64_t>(tex.tbp0) & 0x3FFFull) |
                                ((static_cast<uint64_t>(tex.tbw) & 0x3Full) << 14) |
                                ((static_cast<uint64_t>(tex.psm) & 0x3Full) << 20) |
                                ((static_cast<uint64_t>(state.textureWidth) & 0x7FFull) << 26) |
                                ((static_cast<uint64_t>(state.textureHeight) & 0x7FFull) << 37) |
                                ((static_cast<uint64_t>(texa) & 0xFFFFull) << 48);
        const uint64_t fKeyHi = (static_cast<uint64_t>(texa >> 16) & 0xFFull) |
                                (indexed ? (((static_cast<uint64_t>(tex.cpsm) & 0x3Full) << 8) |
                                            ((static_cast<uint64_t>(tex.csm) & 1ull) << 14) |
                                            ((static_cast<uint64_t>(tex.csa) & 0x1Full) << 15) |
                                            ((static_cast<uint64_t>(clutCacheable ? lastClutCbp : clutSlotRef) & 0xFFFFull) << 20) |
                                            (clutCacheable ? (1ull << 62) : 0ull) |
                                            (1ull << 63))
                                         : 0ull);
        const uint64_t curMaxPGen = maxPageGen(texPageFirst, texPageCount);
        const uint64_t curClutGen = indexed ? (clutCacheable ? lastClutGen : nextGen) : 0ull;
        const uint32_t fSlot = static_cast<uint32_t>(havenMix64(fKeyLo, fKeyHi)) & 16383u;
        FastTexEntry &fe = fastTex[fSlot];
        if (fe.texId != 0u && fe.cacheEvictGen == cacheEvictEpoch &&
            fe.keyLo == fKeyLo && fe.keyHi == fKeyHi &&
            fe.maxPGen == curMaxPGen && fe.clutGen == curClutGen)
        {
            if (fe.lastUsedPtr)
                *fe.lastUsedPtr = ++texClock;
            ++statTexHits;
            ++statTexL1Hits;
            return fe.texId;
        }

        HavenNativeGlNS::TexCacheKey key{};
        key.tbp0 = tex.tbp0;
        key.tbw = tex.tbw;
        key.tpsm = tex.psm;
        key.texW = state.textureWidth;
        key.texH = state.textureHeight;
        key.texa = texa;
        key.texGen = contentKeyRect(tex.tbp0, tex.tbw, tex.psm, 0u, 0u,
                                    key.texW ? key.texW - 1u : 0u, key.texH ? key.texH - 1u : 0u,
                                    texPageFirst, texPageCount);
        if (indexed)
        {
            if (lastClutCacheable && tex.csm == 0u && tex.csa == 0u)
            {
                key.clutKeyLo = lastClutCbp;
                key.clutKeyHi = (tex.cpsm & 0xFFu) | (tex.csm << 8) | (tex.csa << 16) | 0x80000000u;
                key.clutGen = lastClutGen;
            }
            else
            {
                key.clutKeyLo = clutSlotRef;
                key.clutKeyHi = (tex.cpsm & 0xFFu) | (tex.csm << 8) | (tex.csa << 16);
                key.clutGen = nextGen;
            }
        }

        auto it = texCache.find(key);
        if (it != texCache.end())
        {
            it->second.lastUsed = ++texClock;
            ++statTexHits;
            fe = {fKeyLo, fKeyHi, curMaxPGen, curClutGen, cacheEvictEpoch, it->second.tex, &it->second.lastUsed};
            return it->second.tex;
        }
        ++statTexMisses;
        if (indexed && (key.clutKeyHi & 0x80000000u) == 0u)
            ++statTexMissClut;
        {
            uint64_t kh = (static_cast<uint64_t>(key.tbp0) << 40) ^ (static_cast<uint64_t>(key.tbw) << 32) ^ (static_cast<uint64_t>(key.tpsm) << 24) ^
                          (static_cast<uint64_t>(key.texW) << 12) ^ key.texH ^ (static_cast<uint64_t>(key.texa) << 48) ^
                          (static_cast<uint64_t>(key.clutKeyLo) * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(key.clutKeyHi) * 0xC2B2AE3D27D4EB4Full);
            auto sg = texSeenGen.find(kh);
            if (sg == texSeenGen.end()) { ++statTexMissNew; if (texSeenGen.size() > 65536u) texSeenGen.clear(); texSeenGen[kh] = key.texGen; }
            else { if (sg->second != key.texGen) ++statTexMissGen; sg->second = key.texGen; }
        }

        GLuint texId = acquirePooledTex(gl, key.texW, key.texH);

        // 2. Direct PC-side decode -> glTexSubImage2D (zero bufVram / progUpload / progClut / progDecodeTex!)
        bool pcOk = false;
        {
            GlTimer tPc_(tmTex[4]);
            GpuProfScope gp_(*this, gl, 8);
            pcOk = tryDecodePcUpload(gl, texId, state, texa, key.texGen, texPageFirst, texPageCount);
        }
        if (!pcOk)
        {
            GlTimer tVr_(tmTex[5]);
            GpuProfScope gpVr_(*this, gl, 8);
            // 3. Fallback: materialize bufVram & bufClut and decode on GPU via progDecodeTex.
            ensureVramForTex(texPageFirst, texPageCount, indexed);
            gl.UseProgram(progDecodeTex);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
            gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 3, bufClut);
            gl.BindImageTexture(0, texId, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
            gl.Uniform4ui(uDecA, tex.tbp0, tex.tbw, tex.psm, key.texW);
            gl.Uniform4ui(uDecB, key.texH, texa, tex.cpsm, tex.csm);
            gl.Uniform4ui(uDecC, tex.csa, clutSlotRef, 0u, 0u);
            gl.DispatchCompute((key.texW + 7u) / 8u, (key.texH + 7u) / 8u, 1u);
            gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT);
            ++statVramTexDec;
        }

        HavenNativeGlNS::TexCacheEntry entry{};
        entry.tex = texId;
        entry.w = key.texW;
        entry.h = key.texH;
        entry.lastUsed = ++texClock;
        entry.key = key;
        auto [insIt, inserted] = texCache.emplace(key, entry);
        if (inserted)
            texCacheBytes += static_cast<uint64_t>(key.texW) * key.texH * 4ull;
        else
        {
            // Defensive: if key somehow already existed, recycle the newly acquired texture immediately.
            returnToPool(gl, texId, key.texW, key.texH);
            texId = insIt->second.tex;
        }
        fe = {fKeyLo, fKeyHi, curMaxPGen, curClutGen, cacheEvictEpoch, texId, &insIt->second.lastUsed};
        return texId;
    }

    // Bind (or lazily load from bufVram) the target (fbp + zbp) into an FBO.
    template <typename EnsureVramFn>
    void beginPass(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables,
                   uint32_t fbp, uint32_t fbw, uint32_t fpsm, uint32_t zbp, uint32_t zpsm,
                   uint32_t w, uint32_t h, uint32_t fpFirst, uint32_t fpCount, uint32_t dpFirst, uint32_t dpCount,
                   EnsureVramFn &&ensureVramForPages, bool needDepth = true)
    {
        GlTimer glTimer_(tmGl[0]);
        flushLightMaskBatch(gl);
        if (vramFree)
        {
            if (passActive)
                flushVerts(gl);
            syncMipStorageMode(gl);
            syncInternalScale(gl, bufVram, bufSnap, bufTables);
            const uint64_t myCKey = colorSurfKey(fbp, fbw);
            const uint64_t myDKey = depthSurfKey(zbp, fbw, zpsm);
            // Materialize any OTHER dirty surface overlapping these color (and, only if used, depth) pages first.
            for (auto &kv : colorSurfaces)
                if (kv.first != myCKey && kv.second.vramDirty &&
                    (pagesOverlap(kv.second.pageFirst, kv.second.pageCount, fpFirst, fpCount) ||
                     (needDepth && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, dpFirst, dpCount))))
                    storeColorSurface(gl, bufVram, bufSnap, bufTables, kv.second);
            for (auto &kv : depthSurfaces)
                if ((!needDepth || kv.first != myDKey) && kv.second.vramDirty &&
                    (pagesOverlap(kv.second.pageFirst, kv.second.pageCount, fpFirst, fpCount) ||
                     (needDepth && pagesOverlap(kv.second.pageFirst, kv.second.pageCount, dpFirst, dpCount))))
                    storeDepthSurface(gl, bufVram, bufSnap, bufTables, kv.second);

            ColorSurface &cs = ensureColorSurface(gl, bufVram, bufSnap, bufTables, fbp, fbw, w, h, fpFirst, fpCount);
            DepthSurface &ds = ensureDepthSurface(gl, bufVram, bufSnap, bufTables, zbp, fbw, zpsm, w, h, dpFirst, dpCount);
            activeColor = &cs;
            activeDepth = &ds;
            if (needDepth && (zpsm == 0x31u || zpsm == 0x30u))
                cs.lastDepthKey = depthSurfKey(zbp, fbw, zpsm);
            activeFbo = getOrCreateFbo(gl, cs.texColor, ds.texDepth);
            activeFboStencil = getOrCreateStencilFbo(gl, ds.texDepth);

            const bool needLoadC = !cs.gpuValid;
            const bool needLoadD = needDepth && !ds.gpuValid;
            if (needLoadC || needLoadD)
            {
                GpuProfScope gp_(*this, gl, 5);
                if (needLoadC)
                    ensureVramForPages(cs.pageFirst, cs.pageCount);
                if (needLoadD)
                    ensureVramForPages(ds.pageFirst, ds.pageCount);
                const uint32_t lw = std::max(cs.w, ds.w);
                const uint32_t lh = std::max(cs.h, ds.h);
                const uint32_t slw = std::max(cs.scaledW, ds.scaledW);
                const uint32_t slh = std::max(cs.scaledH, ds.scaledH);
                gl.BindFramebuffer(HGL_FRAMEBUFFER, activeFbo);
                gl.Viewport(0, 0, static_cast<GLsizei>(slw), static_cast<GLsizei>(slh));
                gl.Disable(HGL_SCISSOR_TEST);
                gl.Disable(HGL_STENCIL_TEST);
                gl.Disable(HGL_BLEND);
                gl.Disable(HGL_CULL_FACE);
                if (needLoadD)
                {
                    gl.Enable(HGL_DEPTH_TEST);
                    gl.Enable(HGL_DEPTH_CLAMP);
                    gl.DepthFunc(HGL_ALWAYS);
                    gl.DepthMask(HGL_TRUE);
                }
                else
                {
                    gl.Disable(HGL_DEPTH_TEST);
                    gl.DepthMask(HGL_FALSE);
                }
                gl.ColorMask(needLoadC ? HGL_TRUE : HGL_FALSE, needLoadC ? HGL_TRUE : HGL_FALSE,
                             needLoadC ? HGL_TRUE : HGL_FALSE, needLoadC ? HGL_TRUE : HGL_FALSE);

                gl.UseProgram(progLoad);
                gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
                gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
                gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
                gl.Uniform4ui(uLoadTarget, cs.fbp, 0x00u, cs.fbw, ds.zbp);
                gl.Uniform4ui(uLoadTarget2, ds.zpsm, lw, lh, (needLoadC ? 1u : 0u) | (needLoadD ? 2u : 0u));
                gl.Uniform2f(uLoadScaleInv, static_cast<float>(lw) / static_cast<float>(std::max(slw, 1u)),
                             static_cast<float>(lh) / static_cast<float>(std::max(slh, 1u)));
                gl.BindVertexArray(vaoEmpty);
                gl.DrawArrays(HGL_TRIANGLES, 0, 3);
                gl.BindVertexArray(0);
                gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
                gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);
                gl.DepthMask(HGL_TRUE);

                if (needLoadC)
                {
                    cs.gpuValid = true;
                    cs.vramDirty = false;
                    cs.alphaWritten = false;
                    cs.rttCopyGen = 0ull;
                    cs.palCopyGen = 0ull;
                    cs.palValidX0 = cs.palValidY0 = cs.palValidX1 = cs.palValidY1 = 0u;
                    ++cs.surfaceGen;
                    cs.markAllDirty();
                }
                if (needLoadD)
                {
                    ds.gpuValid = true;
                    ds.vramDirty = false;
                    ds.stencilValid = false;
                }
                ++statRtLoads;
            }

            passActive = true;
            depthDirty = false;
            curDepthLoaded = needDepth;
            stencilValid = needDepth && ds.stencilValid;
            curFbp = fbp; curFbw = fbw; curFpsm = fpsm;
            curZbp = zbp; curZpsm = zpsm;
            curW = cs.w; curH = cs.h;
            curScaledW = cs.scaledW; curScaledH = cs.scaledH;
            framePageFirst = cs.pageFirst; framePageCount = cs.pageCount;
            depthPageFirst = ds.pageFirst; depthPageCount = ds.pageCount;
            verts.clear();
            cmds.clear();
            ++statPasses;
            return;
        }

        ensureVramForPages(fpFirst, fpCount);
        ensureVramForPages(dpFirst, dpCount);
        ensureFbo(gl, w, h);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, fbo);
        gl.Viewport(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
        gl.Disable(HGL_SCISSOR_TEST);
        gl.Disable(HGL_STENCIL_TEST);
        gl.Disable(HGL_BLEND);
        gl.Disable(HGL_CULL_FACE);
        gl.Enable(HGL_DEPTH_TEST);
        gl.Enable(HGL_DEPTH_CLAMP);
        gl.DepthFunc(HGL_ALWAYS);
        gl.DepthMask(HGL_TRUE);
        gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);

        gl.UseProgram(progLoad);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
        gl.Uniform4ui(uLoadTarget, fbp, 0x00u, fbw, zbp);
        gl.Uniform4ui(uLoadTarget2, zpsm, w, h, 3u);
        gl.Uniform2f(uLoadScaleInv, 1.0f, 1.0f);
        gl.BindVertexArray(vaoEmpty);
        gl.DrawArrays(HGL_TRIANGLES, 0, 3);
        gl.BindVertexArray(0);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);

        passActive = true;
        depthDirty = false;
        stencilValid = false;
        curFbp = fbp; curFbw = fbw; curFpsm = fpsm;
        curZbp = zbp; curZpsm = zpsm;
        curW = w; curH = h;
        curScaledW = w; curScaledH = h;
        framePageFirst = fpFirst; framePageCount = fpCount;
        depthPageFirst = dpFirst; depthPageCount = dpCount;
        verts.clear();
        cmds.clear();
        ++statPasses;
        ++statRtLoads;
    }

    // Populate stencil bit 0 from texColor's destination alpha bit 7 for hardware DATE testing.
    void syncDateStencil(HavenGL &gl, const GLint *rect = nullptr)
    {
        const GLuint targetFbo = vramFree ? activeFbo : fbo;
        const GLuint targetStencilFbo = vramFree ? activeFboStencil : fboStencil;
        const GLuint srcColorTex = vramFree ? activeColor->texColor : texColor;
        gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);
        gl.BindFramebuffer(HGL_FRAMEBUFFER, targetStencilFbo);
        gl.Viewport(0, 0, static_cast<GLsizei>(curScaledW), static_cast<GLsizei>(curScaledH));
        if (rect)
        {
            // haven-local: only the region whose alpha changed since the last sync (scaled pixels x0, y0, w, h)
            gl.Enable(HGL_SCISSOR_TEST);
            gl.Scissor(rect[0], rect[1], rect[2], rect[3]);
        }
        else
            gl.Disable(HGL_SCISSOR_TEST);
        gl.Disable(HGL_BLEND);
        gl.Disable(HGL_DEPTH_TEST);
        gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
        gl.DepthMask(HGL_FALSE);
        gl.Enable(HGL_STENCIL_TEST);
        gl.StencilMask(0xFFu);
        gl.ClearStencil(0);
        gl.Clear(HGL_STENCIL_BUFFER_BIT);
        gl.StencilFunc(HGL_ALWAYS, 1, 0xFFu);
        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_REPLACE);

        gl.UseProgram(progDateStencil);
        gl.ActiveTexture(HGL_TEXTURE0);
        gl.BindTexture(HGL_TEXTURE_2D, srcColorTex);
        gl.BindVertexArray(vaoEmpty);
        gl.DrawArrays(HGL_TRIANGLES, 0, 3);

        gl.BindFramebuffer(HGL_FRAMEBUFFER, targetFbo);
        gl.Viewport(0, 0, static_cast<GLsizei>(curScaledW), static_cast<GLsizei>(curScaledH));
        gl.Enable(HGL_SCISSOR_TEST);
        gl.Enable(HGL_DEPTH_TEST);
        gl.Enable(HGL_DEPTH_CLAMP);
        gl.UseProgram(progDraw);
        gl.Uniform2f(uDrawInvFb, 2.0f / static_cast<float>(curW), 2.0f / static_cast<float>(curH));
        gl.BindVertexArray(vaoDraw);
        stencilValid = true;
        if (vramFree && activeDepth)
            activeDepth->stencilValid = true;
    }

    // Execute queued VBO draw calls into the active FBO.
    void flushVerts(HavenGL &gl)
    {
        flushLightMaskBatch(gl);
        GlTimer glTimer_(tmGl[2]);
        if (!passActive || cmds.empty() || verts.empty())
            return;
        GpuProfScope gp_(*this, gl, 0);

        gl.BindBuffer(HGL_ARRAY_BUFFER, vboDraw);
        const size_t bytes = verts.size() * sizeof(HavenNativeGlNS::GlVert);
        if (bytes > capVbo)
        {
            capVbo = std::max(bytes, capVbo * 2u);
            gl.BufferData(HGL_ARRAY_BUFFER, static_cast<GLsizeiptr>(capVbo), nullptr, HGL_STREAM_DRAW);
        }
        else
        {
            gl.BufferData(HGL_ARRAY_BUFFER, static_cast<GLsizeiptr>(capVbo), nullptr, HGL_STREAM_DRAW);
        }
        gl.BufferSubData(HGL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(bytes), verts.data());

        const GLuint singleFbo = vramFree ? activeFbo : fbo;
        const GLuint singleDepthTex = (vramFree && activeDepth) ? activeDepth->texDepth : texDepth;
        const int reqMsaa = std::min(havenGfxSettings().msaaSamples.load(std::memory_order_relaxed), maxMsaaSupported);
        const int reqAniso = mipStorageOn ? std::min(havenGfxSettings().anisoLevel.load(std::memory_order_relaxed), maxAnisoSupported) : 1;

        // Generate mipmaps BEFORE binding any render-target FBO so NVIDIA doesn't break the MSAA render pass
        if (reqAniso > 1)
        {
            GpuProfScope gpMip_(*this, gl, 9);
            gl.ActiveTexture(HGL_TEXTURE0);
            for (const auto &cmd : cmds)
            {
                const auto &k = cmd.key;
                if (k.texId != 0u && k.linear != 0u && k.wrapU <= 1u && k.wrapV <= 1u &&
                    mipsValid.find(k.texId) == mipsValid.end())
                {
                    gl.BindTexture(HGL_TEXTURE_2D, k.texId);
                    gl.GenerateMipmap(HGL_TEXTURE_2D);
                    mipsValid.insert(k.texId);
                }
            }
            gl.BindTexture(HGL_TEXTURE_2D, 0);
        }

        bool anyDate = false;
        bool any3dDraw = false;
        bool anyDepthTest = false;
        if (reqMsaa > 1)
        {
            for (const auto &cmd : cmds)
            {
                if (cmd.key.date != 0u || cmd.key.blendMode == 16u) { anyDate = true; break; }
                if (cmd.key.ztest >= 2u) anyDepthTest = true;
                if (!cmd.key.zmask || cmd.key.ztest >= 2u) any3dDraw = true;
            }
        }
        // Only apply MSAA to main-resolution 3D scene passes (skip 2D HUD/overlay and small offscreen RTTs
        // so msaaFbo is never destroyed/reallocated mid-frame and 2D/shadow passes don't pay seed+resolve bandwidth).
        const bool isMainFb = (curW >= 512u && curH >= 384u);
        const bool useMsaa = (reqMsaa > 1) && isMainFb && any3dDraw && !anyDate && ensureMsaaTarget(gl, curScaledW, curScaledH, reqMsaa);
        if (useMsaa)
        {
            // Blit COLOR only (mismatched-sample DEPTH/STENCIL blit is illegal/software-stalled in GL 4.3)
            gl.Disable(HGL_SCISSOR_TEST);
            gl.BindFramebuffer(HGL_READ_FRAMEBUFFER, singleFbo);
            gl.BindFramebuffer(HGL_DRAW_FRAMEBUFFER, msaaFbo);
            gl.BlitFramebuffer(0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                               0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                               HGL_COLOR_BUFFER_BIT, HGL_NEAREST);
            gl.BindFramebuffer(HGL_FRAMEBUFFER, msaaFbo);
            gl.Viewport(0, 0, static_cast<GLsizei>(curScaledW), static_cast<GLsizei>(curScaledH));
            if (anyDepthTest && singleDepthTex != 0u)
            {
                gl.Disable(HGL_STENCIL_TEST);
                gl.Disable(HGL_BLEND);
                gl.Disable(HGL_CULL_FACE);
                gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
                gl.Enable(HGL_DEPTH_TEST);
                gl.Enable(HGL_DEPTH_CLAMP);
                gl.DepthFunc(HGL_ALWAYS);
                gl.DepthMask(HGL_TRUE);
                gl.UseProgram(progSeedMsaaDepth);
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.BindTexture(HGL_TEXTURE_2D, singleDepthTex);
                gl.BindVertexArray(vaoEmpty);
                gl.DrawArrays(HGL_TRIANGLES, 0, 3);
                gl.BindTexture(HGL_TEXTURE_2D, 0);
                gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);
            }
            gl.Enable(HGL_MULTISAMPLE);
        }
        else
        {
            gl.BindFramebuffer(HGL_FRAMEBUFFER, singleFbo);
        }
        gl.Viewport(0, 0, static_cast<GLsizei>(curScaledW), static_cast<GLsizei>(curScaledH));
        gl.Enable(HGL_SCISSOR_TEST);
        gl.Disable(HGL_CULL_FACE);
        gl.Enable(HGL_DEPTH_TEST);
        gl.Enable(HGL_DEPTH_CLAMP);
        gl.UseProgram(progDraw);
        gl.Uniform2f(uDrawInvFb, 2.0f / static_cast<float>(curW), 2.0f / static_cast<float>(curH));
        gl.BindVertexArray(vaoDraw);
        const float scScaleX = static_cast<float>(curScaledW) / static_cast<float>(std::max(curW, 1u));
        const float scScaleY = static_cast<float>(curScaledH) / static_cast<float>(std::max(curH, 1u));

        bool wroteColor = false, wroteAlpha = false, wroteDepth = false;
        // haven-local: DATE stencil kept valid outside a dirty rectangle. Terrain tiles alternate an alpha-writing
        // layer with a DATE noise pass; re-syncing the whole stencil from alpha before every noise draw was
        // ~1400 full-screen passes a frame in levdesrl (0.5-7 fps). Now only the alpha written since the last
        // sync is re-synced, and only when the DATE draw overlaps it. (fb pixels, inclusive x0,y0 / exclusive x1,y1)
        bool dateDirtyKnown = false; // true: stencil is valid everywhere except dirty[]
        int dirty[4] = {0, 0, 0, 0};
        auto cmdBox = [&](const HavenNativeGlNS::GlDrawCmd &c, int *b) {
            float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
            for (uint32_t i = c.first; i < c.first + c.count; ++i)
            {
                const auto &v = verts[i];
                x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
            }
            const auto &kk = c.key;
            b[0] = std::max<int>(static_cast<int>(kk.scx0), static_cast<int>(std::floor(std::max(x0, -1.0e6f))) - 1);
            b[1] = std::max<int>(static_cast<int>(kk.scy0), static_cast<int>(std::floor(std::max(y0, -1.0e6f))) - 1);
            b[2] = std::min<int>(static_cast<int>(kk.scx1) + 1, static_cast<int>(std::ceil(std::min(x1, 1.0e6f))) + 2);
            b[3] = std::min<int>(static_cast<int>(kk.scy1) + 1, static_cast<int>(std::ceil(std::min(y1, 1.0e6f))) + 2);
            b[0] = std::max(b[0], 0); b[1] = std::max(b[1], 0);
            b[2] = std::min<int>(b[2], static_cast<int>(curW)); b[3] = std::min<int>(b[3], static_cast<int>(curH));
        };
        const bool dateRects = !(std::getenv("PS2X_GL_DATE_FULL") && std::getenv("PS2X_GL_DATE_FULL")[0] == '1');
        const bool dateInline = !(std::getenv("PS2X_GL_DATE_INLINE") && std::getenv("PS2X_GL_DATE_INLINE")[0] == '0');
        int lastDateIdx = -1;
        for (int ci = static_cast<int>(cmds.size()) - 1; ci >= 0; --ci)
        {
            if (cmds[static_cast<size_t>(ci)].key.date != 0u)
            {
                lastDateIdx = ci;
                break;
            }
        }
        const auto &gfxCfg = havenGfxSettings();
        const float fogScale = gfxCfg.disableFog.load(std::memory_order_relaxed)
                                   ? 0.0f
                                   : (1.0f / havenClampMult(gfxCfg.fogDistanceMultiplier.load(std::memory_order_relaxed)));
        static thread_local std::vector<uint32_t> texSampState;
        static thread_local uint32_t texSampEpoch = 0u;
        if (++texSampEpoch >= 0xFFFFu)
        {
            texSampEpoch = 1u;
            std::fill(texSampState.begin(), texSampState.end(), 0u);
        }
        bool haveScissor = false;
        uint16_t lastScx0 = 0u, lastScy0 = 0u, lastScx1 = 0u, lastScy1 = 0u;
        GLenum lastDepthFunc = 0u;
        int lastBlendMode = -1;
        GLuint lastBoundTex0 = 0u;
        uint32_t lastFogKey = 0xFFFFFFFFu;
        bool haveMode = false;
        uint32_t lastMode0 = 0u, lastMode1 = 0u, lastMode2 = 0u, lastMode3 = 0u;
        auto invalidateGlState = [&]() {
            haveScissor = false;
            lastDepthFunc = 0u;
            lastBlendMode = -1;
            lastBoundTex0 = 0u;
            haveMode = false;
        };
        if (stencilValid)
            dateDirtyKnown = dateRects; // valid everywhere, nothing dirty yet
        for (size_t cmdIdx = 0; cmdIdx < cmds.size(); ++cmdIdx)
        {
            const auto &cmd = cmds[cmdIdx];
            const auto &k = cmd.key;
            if (k.date != 0u)
            {
                bool needSync = !stencilValid;
                int box[4];
                if (needSync && dateDirtyKnown)
                {
                    cmdBox(cmd, box);
                    needSync = !(box[0] >= dirty[2] || box[2] <= dirty[0] || box[1] >= dirty[3] || box[3] <= dirty[1]) &&
                               box[0] < box[2] && box[1] < box[3];
                    if (!needSync)
                        ++statDateSkipped;
                }
                if (needSync && dateDirtyKnown && dirty[0] < dirty[2] && dirty[1] < dirty[3])
                {
                    const GLint sx0 = static_cast<GLint>(std::floor(dirty[0] * scScaleX));
                    const GLint sy0 = static_cast<GLint>(std::floor(dirty[1] * scScaleY));
                    const GLint sx1 = static_cast<GLint>(std::ceil(dirty[2] * scScaleX));
                    const GLint sy1 = static_cast<GLint>(std::ceil(dirty[3] * scScaleY));
                    const GLint r[4] = {sx0, sy0, std::max<GLint>(1, sx1 - sx0), std::max<GLint>(1, sy1 - sy0)};
                    syncDateStencil(gl, r);
                    invalidateGlState();
                    ++statDateRectSyncs;
                    dirty[0] = dirty[1] = dirty[2] = dirty[3] = 0;
                }
                else if (needSync)
                {
                    syncDateStencil(gl);
                    invalidateGlState();
                    ++statDateFullSyncs;
                    dateDirtyKnown = dateRects;
                    dirty[0] = dirty[1] = dirty[2] = dirty[3] = 0;
                }
                gl.Enable(HGL_STENCIL_TEST);
                gl.StencilFunc(HGL_EQUAL, static_cast<GLint>(k.datm), 0xFFu);
                if ((k.colMask & 8u) != 0u && k.fba != 0u && k.datm == 0u)
                {
                    gl.StencilMask(0xFFu);
                    gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_INCR);
                }
                else
                {
                    gl.StencilMask(0x00u);
                    gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_KEEP);
                }
            }
            else
            {
                gl.Disable(HGL_STENCIL_TEST);
            }

            if (!haveScissor || k.scx0 != lastScx0 || k.scy0 != lastScy0 || k.scx1 != lastScx1 || k.scy1 != lastScy1)
            {
                haveScissor = true;
                lastScx0 = k.scx0; lastScy0 = k.scy0; lastScx1 = k.scx1; lastScy1 = k.scy1;
                if (curScaledW == curW && curScaledH == curH)
                {
                    gl.Scissor(k.scx0, k.scy0, static_cast<GLsizei>(k.scx1 - k.scx0 + 1), static_cast<GLsizei>(k.scy1 - k.scy0 + 1));
                }
                else
                {
                    const GLint sx0 = static_cast<GLint>(std::floor(k.scx0 * scScaleX));
                    const GLint sy0 = static_cast<GLint>(std::floor(k.scy0 * scScaleY));
                    const GLint sx1 = static_cast<GLint>(std::ceil((k.scx1 + 1) * scScaleX));
                    const GLint sy1 = static_cast<GLint>(std::ceil((k.scy1 + 1) * scScaleY));
                    gl.Scissor(sx0, sy0, std::max<GLsizei>(1, sx1 - sx0), std::max<GLsizei>(1, sy1 - sy0));
                }
            }

            GLenum df = HGL_ALWAYS;
            if (k.ztest == 2u) df = HGL_GEQUAL;
            else if (k.ztest == 3u) df = HGL_GREATER;
            else if (k.ztest == 0u) df = HGL_NEVER;
            if (df != lastDepthFunc)
            {
                gl.DepthFunc(df);
                lastDepthFunc = df;
            }

            const bool isDstCopyBlend = (k.blendMode == 16u);
            if (isDstCopyBlend)
            {
                ensureDstSnap(gl, curScaledW, curScaledH);
                gl.Disable(HGL_SCISSOR_TEST);
                gl.BindFramebuffer(HGL_READ_FRAMEBUFFER, singleFbo);
                gl.BindFramebuffer(HGL_DRAW_FRAMEBUFFER, dstSnapFbo);
                gl.BlitFramebuffer(0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                                   0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                                   HGL_COLOR_BUFFER_BIT, HGL_NEAREST);
                gl.BindFramebuffer(HGL_FRAMEBUFFER, singleFbo);
                gl.Enable(HGL_SCISSOR_TEST);
                gl.ActiveTexture(HGL_TEXTURE1);
                gl.BindTexture(HGL_TEXTURE_2D, dstSnapTex);
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.Disable(HGL_BLEND);
                lastBlendMode = 0;
            }
            else
            {
                const int effBlend = (k.blendMode == 0u || k.blendMode == 4u || k.blendMode >= 13u) ? 0 : static_cast<int>(k.blendMode);
                if (effBlend != lastBlendMode)
                {
                    if (effBlend == 0)
                    {
                        gl.Disable(HGL_BLEND);
                    }
                    else
                    {
                        if (lastBlendMode <= 0)
                            gl.Enable(HGL_BLEND);
                        switch (effBlend)
                        {
                        case 1: // (Cs - Cd) * C + Cd
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_SRC1_ALPHA, HGL_ONE_MINUS_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 2: // (Cs - 0) * C + Cd
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE, HGL_ONE, HGL_ONE, HGL_ZERO);
                            break;
                        case 3: // (0 - Cs) * C + Cd
                            gl.BlendEquationSeparate(HGL_FUNC_REVERSE_SUBTRACT, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE, HGL_ONE, HGL_ONE, HGL_ZERO);
                            break;
                        case 5: // (0 - Cd) * C + Cd = Cd * (1 - C)
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ZERO, HGL_ONE_MINUS_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 6: // (Cd - 0) * C + 0 = Cd * C
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ZERO, HGL_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 7: // (Cd - 0) * C + Cs = Cs + Cd * C
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE, HGL_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 8: // (Cd - Cs) * C + Cs = Cs * (1 - C) + Cd * C
                            gl.BlendEquationSeparate(HGL_FUNC_ADD, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE_MINUS_SRC1_ALPHA, HGL_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 9:  // (0 - Cd) * C + Cs = Cs - Cd * C
                        case 10: // (Cs - Cd) * C + 0 = Cs * C - Cd * C
                        case 12: // (Cs - Cd) * C + Cs = Cs * (1 + C) - Cd * C
                            gl.BlendEquationSeparate(HGL_FUNC_SUBTRACT, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE, HGL_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        case 11: // (Cd - Cs) * C + 0 = Cd * C - Cs * C
                            gl.BlendEquationSeparate(HGL_FUNC_REVERSE_SUBTRACT, HGL_FUNC_ADD);
                            gl.BlendFuncSeparate(HGL_ONE, HGL_SRC1_ALPHA, HGL_ONE, HGL_ZERO);
                            break;
                        default:
                            gl.Disable(HGL_BLEND);
                            break;
                        }
                    }
                    lastBlendMode = effBlend;
                }
            }

            if (k.texId != 0u)
            {
                if (k.texId != lastBoundTex0)
                {
                    gl.ActiveTexture(HGL_TEXTURE0);
                    gl.BindTexture(HGL_TEXTURE_2D, k.texId);
                    lastBoundTex0 = k.texId;
                }
                const bool useAniso = (reqAniso > 1) && (k.linear != 0u) && (k.wrapU <= 1u) && (k.wrapV <= 1u);
                const uint32_t sampKey = (useAniso ? 1u : 0u) | (k.linear ? 2u : 0u) |
                                         ((k.wrapU == 1u ? 1u : 0u) << 2) | ((k.wrapV == 1u ? 1u : 0u) << 3) |
                                         (static_cast<uint32_t>(reqAniso & 0xFF) << 4);
                const uint32_t sampVal = (texSampEpoch << 16) | sampKey;
                if (k.texId >= texSampState.size())
                    texSampState.resize(static_cast<size_t>(k.texId) + 256u, 0u);
                if (texSampState[k.texId] != sampVal)
                {
                    texSampState[k.texId] = sampVal;
                    if (useAniso)
                    {
                        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_LINEAR_MIPMAP_LINEAR);
                        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_LINEAR);
                        gl.TexParameterf(HGL_TEXTURE_2D, HGL_TEXTURE_MAX_ANISOTROPY_EXT, static_cast<GLfloat>(reqAniso));
                    }
                    else
                    {
                        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, k.linear ? HGL_LINEAR : HGL_NEAREST);
                        gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, k.linear ? HGL_LINEAR : HGL_NEAREST);
                        if (maxAnisoSupported > 1)
                            gl.TexParameterf(HGL_TEXTURE_2D, HGL_TEXTURE_MAX_ANISOTROPY_EXT, 1.0f);
                    }
                    gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, (k.wrapU == 1u) ? HGL_CLAMP_TO_EDGE : HGL_REPEAT);
                    gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, (k.wrapV == 1u) ? HGL_CLAMP_TO_EDGE : HGL_REPEAT);
                }
                if (k.wrapU >= 2u || k.wrapV >= 2u)
                    gl.Uniform4ui(uDrawClamp, k.clampMinU, k.clampMaxU, k.clampMinV, k.clampMaxV);
            }
            if (k.fge != 0u)
            {
                const uint32_t fogKey = static_cast<uint32_t>(k.fogR) | (static_cast<uint32_t>(k.fogG) << 8) | (static_cast<uint32_t>(k.fogB) << 16);
                if (fogKey != lastFogKey)
                {
                    lastFogKey = fogKey;
                    gl.Uniform4f(uDrawFog, k.fogR * (1.0f / 255.0f), k.fogG * (1.0f / 255.0f), k.fogB * (1.0f / 255.0f), fogScale);
                }
            }

            uint32_t blendHi = 0u;
            if (isDstCopyBlend)
            {
                blendHi = static_cast<uint32_t>(k.alphaReg);
            }
            else if (k.blendMode == 2u || k.blendMode == 3u || k.blendMode == 4u || k.blendMode == 10u || k.blendMode == 11u)
            {
                blendHi = 1u;
            }
            else if (k.blendMode == 12u || k.blendMode == 13u)
            {
                blendHi = 2u;
            }
            else if (k.blendMode == 14u)
            {
                blendHi = 3u;
            }
            else if (k.blendMode == 15u)
            {
                blendHi = 4u;
            }
            const uint32_t modeW = (static_cast<uint32_t>(k.fba) << 2) |
                                   (static_cast<uint32_t>(k.wrapU & 3u) << 3) |
                                   (static_cast<uint32_t>(k.wrapV & 3u) << 5) |
                                   (static_cast<uint32_t>(k.linear & 1u) << 7) |
                                   (static_cast<uint32_t>(k.blendFix) << 8) |
                                   (static_cast<uint32_t>(k.fge & 1u) << 17) |
                                   (isDstCopyBlend ? (1u << 18) : 0u) |
                                   (blendHi << 19);
            const uint32_t mode0 = k.texId != 0u ? 1u : 0u;
            if (!haveMode || mode0 != lastMode0 || k.tfx != lastMode1 || k.tcc != lastMode2 || modeW != lastMode3)
            {
                haveMode = true;
                lastMode0 = mode0; lastMode1 = k.tfx; lastMode2 = k.tcc; lastMode3 = modeW;
                gl.Uniform4ui(uDrawMode, mode0, k.tfx, k.tcc, modeW);
            }

            const GLboolean cmR = (k.colMask & 1u) ? HGL_TRUE : HGL_FALSE;
            const GLboolean cmG = (k.colMask & 2u) ? HGL_TRUE : HGL_FALSE;
            const GLboolean cmB = (k.colMask & 4u) ? HGL_TRUE : HGL_FALSE;
            const GLboolean cmA = (k.colMask & 8u) ? HGL_TRUE : HGL_FALSE;
            bool cmdWroteColor = (k.colMask != 0u);
            bool cmdWroteAlpha = ((k.colMask & 8u) != 0u);

            // haven-local: Inline DATE stencil maintenance.
            // When stencil is already valid and more DATE draws follow in this pass, keep stencil == bit7(alpha)
            // directly in singleFbo instead of invalidating and triggering thousands of glMemoryBarrier + FBO-switch
            // syncDateStencil() passes per frame (e.g. levdesrl terrain alternating base + DATE noise tiles).
            bool inlineMaintained = false;
            bool needStencilBit7ZeroFixup = false;
            const bool isZOnlyNever = (k.ate != 0u && k.afail == 2u && k.atst == 0u);
            if (cmdWroteAlpha && !isZOnlyNever && !useMsaa && stencilValid && dateInline &&
                static_cast<int>(cmdIdx) <= lastDateIdx && !isDstCopyBlend)
            {
                const bool hasP2Alpha = (k.ate != 0u && k.afail == 1u && k.zmask == 0u);
                const bool guarOne = (k.fba != 0u) ||
                                     (!hasP2Alpha && k.ate != 0u &&
                                      ((k.atst == 5u && k.aref >= 128u) ||
                                       (k.atst == 6u && k.aref >= 127u) ||
                                       (k.atst == 4u && k.aref >= 128u)));
                const bool guarZero = (k.fba == 0u) && !hasP2Alpha && (k.ate != 0u) &&
                                      ((k.atst == 2u && k.aref <= 128u) ||
                                       (k.atst == 3u && k.aref <= 127u) ||
                                       (k.atst == 4u && k.aref < 128u));
                if (guarOne)
                {
                    gl.Enable(HGL_STENCIL_TEST);
                    if (k.date == 0u)
                    {
                        gl.StencilFunc(HGL_ALWAYS, 1, 0xFFu);
                        gl.StencilMask(0xFFu);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_REPLACE);
                    }
                    else if (k.datm == 0u)
                    {
                        gl.StencilFunc(HGL_EQUAL, 0, 0xFFu);
                        gl.StencilMask(0xFFu);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_INCR);
                    }
                    else
                    {
                        gl.StencilFunc(HGL_EQUAL, 1, 0xFFu);
                        gl.StencilMask(0x00u);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_KEEP);
                    }
                    inlineMaintained = true;
                }
                else if (guarZero)
                {
                    gl.Enable(HGL_STENCIL_TEST);
                    if (k.date == 0u)
                    {
                        gl.StencilFunc(HGL_ALWAYS, 0, 0xFFu);
                        gl.StencilMask(0xFFu);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_REPLACE);
                    }
                    else if (k.datm == 0u)
                    {
                        gl.StencilFunc(HGL_EQUAL, 0, 0xFFu);
                        gl.StencilMask(0x00u);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_KEEP);
                    }
                    else
                    {
                        gl.StencilFunc(HGL_EQUAL, 1, 0xFFu);
                        gl.StencilMask(0xFFu);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_ZERO);
                    }
                    inlineMaintained = true;
                }
                else if (!hasP2Alpha && k.zmask == 0u && (k.date == 0u || k.datm == 1u))
                {
                    gl.Enable(HGL_STENCIL_TEST);
                    if (k.date == 0u)
                    {
                        gl.StencilFunc(HGL_ALWAYS, 1, 0xFFu);
                        gl.StencilMask(0xFFu);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_REPLACE);
                    }
                    else
                    {
                        gl.StencilFunc(HGL_EQUAL, 1, 0xFFu);
                        gl.StencilMask(0x00u);
                        gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_KEEP);
                    }
                    inlineMaintained = true;
                    needStencilBit7ZeroFixup = true;
                }
            }

            auto runStencilBit7ZeroFixup = [&]() {
                if (!needStencilBit7ZeroFixup)
                    return;
                gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
                gl.DepthMask(HGL_FALSE);
                gl.DepthFunc(HGL_EQUAL);
                gl.StencilFunc(k.date != 0u ? HGL_EQUAL : HGL_ALWAYS, k.date != 0u ? 1 : 0, 0xFFu);
                gl.StencilMask(0xFFu);
                gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_ZERO);
                gl.Uniform4ui(uDrawAlpha, k.ate, k.atst, k.aref, 3u);
                gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                ++statDrawCalls;
                gl.DepthFunc(df);
                gl.StencilMask(0x00u);
                gl.StencilOp(HGL_KEEP, HGL_KEEP, HGL_KEEP);
                if (k.date != 0u)
                    gl.StencilFunc(HGL_EQUAL, static_cast<GLint>(k.datm), 0xFFu);
                else
                    gl.Disable(HGL_STENCIL_TEST);
            };

            if (k.ate != 0u && k.afail == 2u) // ZB_ONLY
            {
                if (k.atst == 0u) // NEVER: all pixels fail -> Z-only write (e.g. Z-clear sprites)
                {
                    gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
                    if (k.date != 0u)
                        gl.StencilMask(0x00u);
                    gl.DepthMask(k.zmask == 0u ? HGL_TRUE : HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, 0u, 0u, 0u, 0u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    ++statDrawCalls;
                    cmdWroteColor = false;
                    cmdWroteAlpha = false;
                }
                else if (k.atst == 1u) // ALWAYS: all pixels pass
                {
                    gl.ColorMask(cmR, cmG, cmB, cmA);
                    gl.DepthMask(k.zmask == 0u ? HGL_TRUE : HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, 0u, 0u, 0u, 0u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    ++statDrawCalls;
                    runStencilBit7ZeroFixup();
                }
                else if (k.zmask != 0u) // Z write disabled -> failing pixels write nothing (same as KEEP)
                {
                    gl.ColorMask(cmR, cmG, cmB, cmA);
                    gl.DepthMask(HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, 1u, k.atst, k.aref, 0u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    ++statDrawCalls;
                }
                else // General 2-pass ZB_ONLY: pass 1 writes color+Z for passing, pass 2 writes Z-only for failing
                {
                    gl.ColorMask(cmR, cmG, cmB, cmA);
                    gl.DepthMask(HGL_TRUE);
                    gl.Uniform4ui(uDrawAlpha, 1u, k.atst, k.aref, 1u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    runStencilBit7ZeroFixup();
                    gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
                    if (k.date != 0u)
                        gl.StencilMask(0x00u);
                    else if (inlineMaintained)
                        gl.Disable(HGL_STENCIL_TEST);
                    gl.DepthMask(HGL_TRUE);
                    gl.Uniform4ui(uDrawAlpha, 1u, k.atst, k.aref, 2u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    statDrawCalls += 2u;
                }
            }
            else
            {
                const bool needTwoPass = (k.ate != 0u) && (k.afail == 1u || k.afail == 3u) &&
                                         (k.zmask == 0u || (k.afail == 3u && (k.colMask & 8u) != 0u));
                const bool skipAte = (k.ate != 0u) && (k.afail == 1u || k.afail == 3u) && !needTwoPass;

                if (!needTwoPass)
                {
                    gl.ColorMask(cmR, cmG, cmB, cmA);
                    gl.DepthMask(k.zmask == 0u ? HGL_TRUE : HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, skipAte ? 0u : k.ate, k.atst, k.aref, 0u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    ++statDrawCalls;
                    runStencilBit7ZeroFixup();
                }
                else
                {
                    gl.ColorMask(cmR, cmG, cmB, cmA);
                    gl.DepthMask(k.zmask == 0u ? HGL_TRUE : HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, 1u, k.atst, k.aref, 1u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    runStencilBit7ZeroFixup();
                    const bool p2WriteA = (k.afail != 3u) && ((k.colMask & 8u) != 0u);
                    gl.ColorMask(cmR, cmG, cmB, p2WriteA ? HGL_TRUE : HGL_FALSE);
                    if (k.date != 0u && !p2WriteA)
                        gl.StencilMask(0x00u);
                    else if (k.date == 0u && inlineMaintained && !p2WriteA)
                        gl.Disable(HGL_STENCIL_TEST);
                    gl.DepthMask(HGL_FALSE);
                    gl.Uniform4ui(uDrawAlpha, 1u, k.atst, k.aref, 2u);
                    gl.DrawArrays(HGL_TRIANGLES, static_cast<GLint>(cmd.first), static_cast<GLsizei>(cmd.count));
                    statDrawCalls += 2u;
                }
            }
            if (cmdWroteColor)
                wroteColor = true;
            if (cmdWroteAlpha)
                wroteAlpha = true;
            if (k.zmask == 0u)
            {
                depthDirty = true;
                wroteDepth = true;
            }
            if (cmdWroteAlpha && !inlineMaintained && !(k.date != 0u && k.fba != 0u))
            {
                if (dateDirtyKnown)
                {
                    int box[4];
                    cmdBox(cmd, box);
                    if (box[0] < box[2] && box[1] < box[3])
                    {
                        if (dirty[0] >= dirty[2] || dirty[1] >= dirty[3])
                            std::memcpy(dirty, box, sizeof(box));
                        else
                        {
                            dirty[0] = std::min(dirty[0], box[0]); dirty[1] = std::min(dirty[1], box[1]);
                            dirty[2] = std::max(dirty[2], box[2]); dirty[3] = std::max(dirty[3], box[3]);
                        }
                    }
                }
                stencilValid = false;
                if (vramFree && activeDepth)
                    activeDepth->stencilValid = false;
            }
        }

        gl.BindVertexArray(0);
        if (useMsaa)
        {
            gl.Disable(HGL_MULTISAMPLE);
            gl.Disable(HGL_SCISSOR_TEST);
            gl.BindFramebuffer(HGL_READ_FRAMEBUFFER, msaaFbo);
            gl.BindFramebuffer(HGL_DRAW_FRAMEBUFFER, singleFbo);
            gl.BlitFramebuffer(0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                               0, 0, static_cast<GLint>(curScaledW), static_cast<GLint>(curScaledH),
                               HGL_COLOR_BUFFER_BIT, HGL_NEAREST);
            if (wroteDepth && msaaDepthTex != 0u)
            {
                gl.BindFramebuffer(HGL_FRAMEBUFFER, singleFbo);
                gl.Viewport(0, 0, static_cast<GLsizei>(curScaledW), static_cast<GLsizei>(curScaledH));
                gl.Disable(HGL_STENCIL_TEST);
                gl.Disable(HGL_BLEND);
                gl.Disable(HGL_CULL_FACE);
                gl.ColorMask(HGL_FALSE, HGL_FALSE, HGL_FALSE, HGL_FALSE);
                gl.Enable(HGL_DEPTH_TEST);
                gl.Enable(HGL_DEPTH_CLAMP);
                gl.DepthFunc(HGL_ALWAYS);
                gl.DepthMask(HGL_TRUE);
                gl.UseProgram(progResolveMsaaDepth);
                gl.ActiveTexture(HGL_TEXTURE0);
                gl.BindTexture(HGL_TEXTURE_2D_MULTISAMPLE, msaaDepthTex);
                gl.BindVertexArray(vaoEmpty);
                gl.DrawArrays(HGL_TRIANGLES, 0, 3);
                gl.BindTexture(HGL_TEXTURE_2D_MULTISAMPLE, 0);
                gl.BindVertexArray(0);
            }
        }
        gl.BindFramebuffer(HGL_FRAMEBUFFER, 0);
        gl.Disable(HGL_SCISSOR_TEST);
        gl.Disable(HGL_STENCIL_TEST);
        gl.StencilMask(0xFFu);
        gl.Disable(HGL_BLEND);
        gl.Disable(HGL_DEPTH_TEST);
        gl.Disable(HGL_DEPTH_CLAMP);
        gl.ColorMask(HGL_TRUE, HGL_TRUE, HGL_TRUE, HGL_TRUE);
        gl.DepthMask(HGL_TRUE);

        if (vramFree)
        {
            if (wroteColor && activeColor)
            {
                activeColor->vramDirty = true;
                if (wroteAlpha) activeColor->alphaWritten = true;
                ++activeColor->surfaceGen;
                // Compute tight dirty bounding box of vertices drawn into activeColor (cuts dark-cave RTT copy cost by ~50x!)
                float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                for (const auto &v : verts)
                {
                    if (v.x < minX) minX = v.x;
                    if (v.x > maxX) maxX = v.x;
                    if (v.y < minY) minY = v.y;
                    if (v.y > maxY) maxY = v.y;
                }
                if (maxX > minX && maxY > minY)
                {
                    const float scX = static_cast<float>(activeColor->scaledW) / static_cast<float>(std::max(activeColor->w, 1u));
                    const float scY = static_cast<float>(activeColor->scaledH) / static_cast<float>(std::max(activeColor->h, 1u));
                    const uint32_t sx0 = static_cast<uint32_t>(std::max(0.0f, std::floor(minX * scX) - 1.0f));
                    const uint32_t sy0 = static_cast<uint32_t>(std::max(0.0f, std::floor(minY * scY) - 1.0f));
                    const uint32_t sx1 = static_cast<uint32_t>(std::min(static_cast<float>(activeColor->scaledW), std::ceil(maxX * scX) + 1.0f));
                    const uint32_t sy1 = static_cast<uint32_t>(std::min(static_cast<float>(activeColor->scaledH), std::ceil(maxY * scY) + 1.0f));
                    activeColor->markDirtyRect(sx0, sy0, sx1, sy1);
                }
                else
                    activeColor->markAllDirty();
                const uint64_t myCKey = colorSurfKey(activeColor->fbp, activeColor->fbw);
                for (auto &kv : colorSurfaces)
                    if (kv.first != myCKey && kv.second.gpuValid &&
                        pagesOverlap(kv.second.pageFirst, kv.second.pageCount, activeColor->pageFirst, activeColor->pageCount))
                        kv.second.invalidateGpu(false);
                for (auto &kv : depthSurfaces)
                    if (&kv.second != activeDepth && kv.second.gpuValid &&
                        pagesOverlap(kv.second.pageFirst, kv.second.pageCount, activeColor->pageFirst, activeColor->pageCount))
                        kv.second.gpuValid = false;
            }
            if (wroteDepth && activeDepth)
            {
                activeDepth->vramDirty = true;
                const uint64_t myDKey = depthSurfKey(activeDepth->zbp, activeDepth->fbw, activeDepth->zpsm);
                for (auto &kv : colorSurfaces)
                    if (&kv.second != activeColor && kv.second.gpuValid &&
                        pagesOverlap(kv.second.pageFirst, kv.second.pageCount, activeDepth->pageFirst, activeDepth->pageCount))
                        kv.second.invalidateGpu(false);
                for (auto &kv : depthSurfaces)
                    if (kv.first != myDKey && kv.second.gpuValid &&
                        pagesOverlap(kv.second.pageFirst, kv.second.pageCount, activeDepth->pageFirst, activeDepth->pageCount))
                        kv.second.gpuValid = false;
            }
        }

        verts.clear();
        cmds.clear();
    }

    // End the active GL pass. In VRAM-free mode this only flushes queued draws into the persistent FBO
    // (no bufVram store!); call materializePages / materializeAll when bufVram actually needs the pixels.
    void endPass(HavenGL &gl, GLuint bufVram, GLuint bufSnap, GLuint bufTables)
    {
        GlTimer glTimer_(tmGl[1]);
        flushLightMaskBatch(gl);
        if (!passActive)
            return;
        flushVerts(gl);
        if (vramFree)
        {
            passActive = false;
            activeColor = nullptr;
            activeDepth = nullptr;
            depthDirty = false;
            return;
        }
        gl.MemoryBarrier(HGL_FRAMEBUFFER_BARRIER_BIT | HGL_TEXTURE_FETCH_BARRIER_BIT);

        gl.UseProgram(progStore);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 0, bufVram);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 5, bufSnap);
        gl.BindBufferBase(HGL_SHADER_STORAGE_BUFFER, 7, bufTables);
        gl.ActiveTexture(HGL_TEXTURE0);
        gl.BindTexture(HGL_TEXTURE_2D, texColor);
        gl.ActiveTexture(HGL_TEXTURE1);
        gl.BindTexture(HGL_TEXTURE_2D, texDepth);
        gl.Uniform4ui(uStoreTarget, curFbp, curFpsm, curFbw, curZbp);
        gl.Uniform4ui(uStoreTarget2, curZpsm, curW, curH, depthDirty ? 3u : 1u);
        gl.Uniform2f(uStoreScale, 1.0f, 1.0f);
        gl.DispatchCompute((curW + 15u) / 16u, (curH + 15u) / 16u, 1u);
        gl.MemoryBarrier(HGL_ALL_BARRIER_BITS);

        bumpPages(framePageFirst, framePageCount);
        if (depthDirty)
            bumpPages(depthPageFirst, depthPageCount);
        passActive = false;
        depthDirty = false;
        ++statRtStores;
    }

    // Check if a GSDrawState is eligible for native hardware GL rendering and fill out its GlStateKey.
    static bool isByteAlignedFbmsk(uint32_t m)
    {
        for (int i = 0; i < 4; ++i)
        {
            const uint32_t b = (m >> (i * 8)) & 0xFFu;
            if (b != 0x00u && b != 0xFFu)
                return false;
        }
        return true;
    }

    static bool buildKey(const GSDrawState &state, HavenNativeGlNS::GlStateKey &k, bool selfAlias, bool depthAlias, bool allowSelfAlias = false)
    {
        const auto &ctx = state.context;
        if (ctx.frame.psm != GS_PSM_CT32 && ctx.frame.psm != GS_PSM_CT24)
            return false;
        if (ctx.zbuf.psm != GS_PSM_Z24 && ctx.zbuf.psm != GS_PSM_Z32)
            return false;
        if (!isByteAlignedFbmsk(ctx.frame.fbmsk))
            return false;
        if (state.pabe)
            return false;
        if (ctx.scissor.x0 > ctx.scissor.x1 || ctx.scissor.y0 > ctx.scissor.y1)
            return false;
        if (ctx.scissor.x1 >= 1024u || ctx.scissor.y1 >= 1024u)
            return false;
        const uint8_t date = static_cast<uint8_t>((ctx.test >> 14) & 1ull);
        const uint8_t datm = static_cast<uint8_t>((ctx.test >> 15) & 1ull);
        const uint8_t ate = static_cast<uint8_t>(ctx.test & 1ull);
        const uint8_t atst = static_cast<uint8_t>((ctx.test >> 1) & 7ull);
        const uint8_t aref = static_cast<uint8_t>((ctx.test >> 4) & 0xFFull);
        const uint8_t afail = static_cast<uint8_t>((ctx.test >> 12) & 3ull);

        std::memset(&k, 0, sizeof(k));
        k.scx0 = static_cast<uint16_t>(ctx.scissor.x0);
        k.scy0 = static_cast<uint16_t>(ctx.scissor.y0);
        k.scx1 = static_cast<uint16_t>(ctx.scissor.x1);
        k.scy1 = static_cast<uint16_t>(ctx.scissor.y1);
        k.ztest = static_cast<uint8_t>((ctx.test >> 17) & 3ull);
        k.zmask = ctx.zbuf.zmask ? 1u : 0u;
        const bool isCt24 = (ctx.frame.psm == GS_PSM_CT24);
        k.colMask = ((ctx.frame.fbmsk & 0x000000FFu) ? 0u : 1u) |
                    ((ctx.frame.fbmsk & 0x0000FF00u) ? 0u : 2u) |
                    ((ctx.frame.fbmsk & 0x00FF0000u) ? 0u : 4u) |
                    ((isCt24 || (ctx.frame.fbmsk & 0xFF000000u)) ? 0u : 8u);
        k.ate = ate; k.atst = atst; k.aref = aref; k.afail = afail;
        k.date = date; k.datm = datm;
        k.fba = isCt24 ? 0u : static_cast<uint8_t>(ctx.fba & 1ull);
        if (state.prim.fge)
        {
            k.fge = 1u;
            k.fogR = state.fogR;
            k.fogG = state.fogG;
            k.fogB = state.fogB;
        }

        if (state.prim.abe && (k.colMask & 7u) != 0u)
        {
            const uint32_t asel = static_cast<uint32_t>(ctx.alpha & 3u);
            const uint32_t bsel = static_cast<uint32_t>((ctx.alpha >> 2) & 3u);
            const uint32_t csel = static_cast<uint32_t>((ctx.alpha >> 4) & 3u);
            const uint32_t dsel = static_cast<uint32_t>((ctx.alpha >> 6) & 3u);
            const uint32_t fix = static_cast<uint32_t>((ctx.alpha >> 32) & 0xFFu);
            const uint32_t aC = (asel == 3u) ? 2u : asel;
            const uint32_t bC = (bsel == 3u) ? 2u : bsel;
            const uint32_t cC = (csel == 3u) ? 2u : csel;
            const uint32_t dC = (dsel == 3u) ? 2u : dsel;
            if (aC == bC && dC == 0u) // (A - A) * C + Cs == Cs (e.g. alpha=0x00)
            {
                k.blendMode = 0u;
            }
            else if (aC == bC && dC == 1u) // (A - A) * C + Cd == Cd (RGB unchanged)
            {
                k.colMask &= 8u;
                k.blendMode = 0u;
            }
            else if (aC == bC && dC == 2u) // (A - A) * C + 0 == 0
            {
                k.blendMode = 15u;
            }
            else if (cC == 1u) // Ad (destination alpha / 128) -> exact uDstCopy blend
            {
                k.blendFix = 0u;
                k.blendMode = 16u;
                k.alphaReg = static_cast<uint8_t>(aC | (bC << 2) | (cC << 4) | (dC << 6));
            }
            else
            {
                k.blendFix = (cC == 2u) ? static_cast<uint8_t>(std::min<uint32_t>(fix, 254u) + 1u) : 0u;
                if (aC == 0u && bC == 1u && dC == 1u)      k.blendMode = 1u;  // (Cs - Cd) * C + Cd
                else if (aC == 0u && bC == 2u && dC == 1u) k.blendMode = 2u;  // (Cs - 0)  * C + Cd
                else if (aC == 2u && bC == 0u && dC == 1u) k.blendMode = 3u;  // (0  - Cs) * C + Cd
                else if (aC == 0u && bC == 2u && dC == 2u) k.blendMode = 4u;  // (Cs - 0)  * C + 0
                else if (aC == 2u && bC == 1u && dC == 1u) k.blendMode = 5u;  // (0  - Cd) * C + Cd = Cd*(1-C)
                else if (aC == 1u && bC == 2u && dC == 2u) k.blendMode = 6u;  // (Cd - 0)  * C + 0  = Cd*C
                else if (aC == 1u && bC == 2u && dC == 0u) k.blendMode = 7u;  // (Cd - 0)  * C + Cs = Cs + Cd*C
                else if (aC == 1u && bC == 0u && dC == 0u) k.blendMode = 8u;  // (Cd - Cs) * C + Cs = Cs*(1-C) + Cd*C
                else if (aC == 2u && bC == 1u && dC == 0u) k.blendMode = 9u;  // (0  - Cd) * C + Cs = Cs - Cd*C
                else if (aC == 0u && bC == 1u && dC == 2u) k.blendMode = 10u; // (Cs - Cd) * C + 0  = Cs*C - Cd*C
                else if (aC == 1u && bC == 0u && dC == 2u) k.blendMode = 11u; // (Cd - Cs) * C + 0  = Cd*C - Cs*C
                else if (aC == 0u && bC == 1u && dC == 0u) k.blendMode = 12u; // (Cs - Cd) * C + Cs = Cs*(1+C) - Cd*C
                else if (aC == 0u && bC == 2u && dC == 0u) k.blendMode = 13u; // (Cs - 0)  * C + Cs = Cs*(1+C)
                else if (aC == 2u && bC == 0u && dC == 0u) k.blendMode = 14u; // (0  - Cs) * C + Cs = Cs*(1-C)
                else if ((aC == 2u && bC == 0u && dC == 2u) || (aC == 2u && bC == 1u && dC == 2u))
                    k.blendMode = 15u; // -Cs*C or -Cd*C -> 0
                else
                {
                    k.blendMode = 16u; // exact uDstCopy blend (e.g. (Cd-0)*C+Cd, (Cd-Cs)*C+Cd)
                    k.alphaReg = static_cast<uint8_t>(aC | (bC << 2) | (cC << 4) | (dC << 6));
                }
            }
        }

        if (state.prim.tme)
        {
            if (state.prim.fst || (selfAlias && !allowSelfAlias) || (depthAlias && !ctx.zbuf.zmask))
                return false;
            const uint8_t wu = static_cast<uint8_t>(ctx.clamp & 3u);
            const uint8_t wv = static_cast<uint8_t>((ctx.clamp >> 2) & 3u);
            if (ctx.tex0.tfx > 3u)
                return false;
            k.linear = state.linearFilter ? 1u : 0u;
            k.wrapU = wu;
            k.wrapV = wv;
            if (wu >= 2u || wv >= 2u)
            {
                k.clampMinU = static_cast<uint16_t>((ctx.clamp >> 4) & 0x3FFu);
                k.clampMaxU = static_cast<uint16_t>((ctx.clamp >> 14) & 0x3FFu);
                k.clampMinV = static_cast<uint16_t>((ctx.clamp >> 24) & 0x3FFu);
                k.clampMaxV = static_cast<uint16_t>((ctx.clamp >> 34) & 0x3FFu);
            }
            k.tfx = ctx.tex0.tfx;
            k.tcc = ctx.tex0.tcc ? 1u : 0u;
        }
        return true;
    }

    void printStats(double secs)
    {
        if (!ready)
            return;
        if (statStrips || statTris || statFallbacks)
        {
            std::fprintf(stderr, "[haven-gl] per s: strips %.0f tris %.0f draws %.0f passes %.0f | tex hit %.0f (L1 %.0f) miss %.0f (cache %zu, %.1f MB) | fallbacks %.0f\n",
                         statStrips / secs, statTris / secs, statDrawCalls / secs, statPasses / secs,
                         statTexHits / secs, statTexL1Hits / secs, statTexMisses / secs, texCache.size(),
                         static_cast<double>(texCacheBytes) / (1024.0 * 1024.0), statFallbacks / secs);
        }
        if (statDateSkipped || statDateRectSyncs || statDateFullSyncs)
            std::fprintf(stderr, "[haven-gl] DATE stencil per s: full syncs %.0f, rect syncs %.0f, skipped %.0f\n",
                         statDateFullSyncs / secs, statDateRectSyncs / secs, statDateSkipped / secs);
        statDateSkipped = statDateRectSyncs = statDateFullSyncs = 0;
        if (statFallbacks)
        {
            static const char *kWhy[13] = {"gl-off", "tex-sprite", "fb/z-overlap", "fb-psm", "z-psm", "fbmsk", "fog/pabe/fba",
                                           "scissor", "dest-alpha", "atest-zb", "blend", "texture", "fb-wrap"};
            std::fprintf(stderr, "[haven-gl] fallback reasons per s:");
            for (int i = 0; i < 13; ++i)
                if (statWhy[i])
                    std::fprintf(stderr, " %s %.0f", kWhy[i], statWhy[i] / secs);
            std::fprintf(stderr, "\n");
        }
        for (auto &w : statWhy) w = 0;
        std::fprintf(stderr, "[haven-gl] cpu ms per s: begin %.0f end %.0f flush %.0f tex %.0f strip %.0f fallback %.0f | compute submit %.0f flushDraws %.0f\n",
                     tmGl[0] / secs, tmGl[1] / secs, tmGl[2] / secs, tmGl[3] / secs, tmGl[4] / secs, tmGl[5] / secs, tmGl[6] / secs, tmGl[7] / secs);
        for (auto &t : tmGl) t = 0.0;
        std::fprintf(stderr, "[haven-gl] tex misses per s: %.0f uncacheable-CLUT, %.0f newer-blocks, %.0f never-seen | pool reuse %.0f reclaim %.0f alloc %.0f(%ux%u) del %.0f evict %.0f (ready %zu retired %zu) | texMs: ev %.0f alloc %.0f pc %.0f vr %.0f\n",
                     statTexMissClut / secs, statTexMissGen / secs, statTexMissNew / secs, statPoolReuse / secs, statReclaimed / secs, statPoolAllocs / secs, lastAllocW, lastAllocH, statPoolDel / secs, statEvicts / secs, readyPoolCount, retiredBatches.size(),
                     tmTex[2] / secs, tmTex[3] / secs, tmTex[4] / secs, tmTex[5] / secs);
        for (auto &t : tmTex) t = 0.0;
        std::fprintf(stderr, "[haven-gl] vram-free per s: rtLoad %.0f rtStore %.0f dirClear %.0f dirPres %.0f rttDir %.0f pcTex %.0f vramTex %.0f pcClut %.0f (surfs %zuC/%zuD pcUp %zu)\n",
                     statRtLoads / secs, statRtStores / secs, statDirectClears / secs, statDirectPresent / secs,
                     statRttDirect / secs, statPcTexDec / secs, statVramTexDec / secs, statPcClut / secs,
                     colorSurfaces.size(), depthSurfaces.size(), pcUploads.size());
        if (gpuProfEnabled())
        {
            static const char *kGpuNames[kGpuProfSlots] = {"draw", "rttPal", "rttCopy", "lmZCopy", "lmBit", "rtLoad",
                                                          "rtStore", "shadow", "texUp", "mips", "present", "msaa"};
            double sum = 0.0;
            std::string line = "[haven-gl] GPU ms/s (per s):";
            for (int i = 0; i < kGpuProfSlots; ++i)
            {
                sum += gpuProfMs[i];
                if (!gpuProfCnt[i])
                    continue;
                char b[80];
                std::snprintf(b, sizeof(b), " %s %.1f(%.0f)", kGpuNames[i], gpuProfMs[i] / secs, gpuProfCnt[i] / secs);
                line += b;
            }
            char b2[200];
            std::snprintf(b2, sizeof(b2), " | measured %.0f ms/s, GPU frame span %.0f ms/s over %.0f frames/s (%.1f ms/frame)\n",
                          sum / secs, gpuFrameSpanMs / secs, gpuFrameCount / secs,
                          gpuFrameCount ? gpuFrameSpanMs / static_cast<double>(gpuFrameCount) : 0.0);
            line += b2;
            std::fputs(line.c_str(), stderr);
            for (int i = 0; i < kGpuProfSlots; ++i) { gpuProfMs[i] = 0.0; gpuProfCnt[i] = 0; }
            gpuFrameSpanMs = 0.0;
            gpuFrameCount = 0ull;
        }
        statTexMissClut = statTexMissGen = statTexMissNew = statPoolReuse = statPoolAllocs = statPoolDel = statEvicts = statReclaimed = 0;
        statRtLoads = statRtStores = statDirectClears = statDirectPresent = statRttDirect = statPcTexDec = statVramTexDec = statPcClut = 0;
        statStrips = statTris = statDrawCalls = statPasses = statTexHits = statTexL1Hits = statTexMisses = statFallbacks = 0;
    }
};
