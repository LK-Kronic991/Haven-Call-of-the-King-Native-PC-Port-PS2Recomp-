// haven-local: GPU Optical-Flow Frame Generation (OpenGL 4.3 Compute)
// Runs on the main window's OpenGL 4.3 context using the shared GS direct-present texture pair
// (prevTex, curTex). Keeps Haven's EE simulation locked at 60 Hz (zero physics/timing issues)
// while synthesizing smooth intermediate frames at 120 / 180 / 240 Hz (or Monitor Hz).
#pragma once

#include "haven_gfx_settings.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace HavenFrameGenNS
{
#ifdef _WIN32
#define HFG_API __stdcall
#else
#define HFG_API
#endif

    using GLuint = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLenum = unsigned int;
    using GLboolean = unsigned char;
    using GLbitfield = unsigned int;
    using GLfloat = float;

    constexpr GLenum kGL_TEXTURE_2D = 0x0DE1;
    constexpr GLenum kGL_TEXTURE0 = 0x84C0;
    constexpr GLenum kGL_TEXTURE1 = 0x84C1;
    constexpr GLenum kGL_TEXTURE2 = 0x84C2;
    constexpr GLenum kGL_TEXTURE3 = 0x84C3;
    constexpr GLenum kGL_RGBA8 = 0x8058;
    constexpr GLenum kGL_R16F = 0x822D;
    constexpr GLenum kGL_RG16F = 0x822F;
    constexpr GLenum kGL_RGBA16F = 0x881A;
    constexpr GLenum kGL_TEXTURE_MIN_FILTER = 0x2801;
    constexpr GLenum kGL_TEXTURE_MAG_FILTER = 0x2800;
    constexpr GLenum kGL_TEXTURE_WRAP_S = 0x2802;
    constexpr GLenum kGL_TEXTURE_WRAP_T = 0x2803;
    constexpr GLenum kGL_LINEAR = 0x2601;
    constexpr GLenum kGL_CLAMP_TO_EDGE = 0x812F;
    constexpr GLenum kGL_COMPUTE_SHADER = 0x91B9;
    constexpr GLenum kGL_COMPILE_STATUS = 0x8B81;
    constexpr GLenum kGL_LINK_STATUS = 0x8B82;
    constexpr GLenum kGL_WRITE_ONLY = 0x88B9;
    constexpr GLbitfield kGL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020;
    constexpr GLbitfield kGL_TEXTURE_FETCH_BARRIER_BIT = 0x00000008;
    constexpr GLenum kGL_CURRENT_PROGRAM = 0x8B8D;
    constexpr GLenum kGL_ACTIVE_TEXTURE = 0x84E0;
    constexpr GLenum kGL_TEXTURE_BINDING_2D = 0x8069;

    // Pass 1: Downsample RGBA8 -> R16F luma (or R16F -> R16F half-size pyramid)
    static const char kLumaCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uSrc;
layout(r16f, binding = 0) writeonly uniform image2D uDst;
uniform ivec2 uDstSize;
uniform int uIsLuma;
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uDstSize.x || p.y >= uDstSize.y) return;
    vec2 uv = (vec2(p) + 0.5) / vec2(uDstSize);
    vec2 px = 0.25 / vec2(uDstSize);
    // 4-tap box downsample for anti-aliased pyramid
    vec4 s0 = texture(uSrc, uv + vec2(-px.x, -px.y));
    vec4 s1 = texture(uSrc, uv + vec2( px.x, -px.y));
    vec4 s2 = texture(uSrc, uv + vec2(-px.x,  px.y));
    vec4 s3 = texture(uSrc, uv + vec2( px.x,  px.y));
    vec4 avg = 0.25 * (s0 + s1 + s2 + s3);
    float l = (uIsLuma != 0) ? avg.r : dot(avg.rgb, vec3(0.299, 0.587, 0.114));
    imageStore(uDst, p, vec4(l, 0.0, 0.0, 0.0));
}
)GLSL";

    // Pass 2: Coarse-to-fine optical flow (5x5 SAD block match + parabolic subpixel refinement)
    static const char kFlowCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uLumaA;
layout(binding = 1) uniform sampler2D uLumaB;
layout(binding = 2) uniform sampler2D uCoarseFlow;
layout(rg16f, binding = 0) writeonly uniform image2D uFlowOut;
uniform ivec2 uSize;
uniform int uHasCoarse;
uniform int uRadius;

float patchSad(vec2 uvA, vec2 uvB, vec2 invSz) {
    float sad = 0.0;
    // 5x5 sparse-weighted pattern (13 taps: fast and noise-resistant)
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            if (((dx + dy) & 1) != 0 && (abs(dx) == 2 || abs(dy) == 2)) continue;
            vec2 off = vec2(float(dx), float(dy)) * invSz;
            float a = texture(uLumaA, uvA + off).r;
            float b = texture(uLumaB, uvB + off).r;
            sad += abs(a - b);
        }
    }
    return sad;
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uSize.x || p.y >= uSize.y) return;
    vec2 invSz = 1.0 / vec2(uSize);
    vec2 uv = (vec2(p) + 0.5) * invSz;

    vec2 baseMv = (uHasCoarse != 0) ? (texture(uCoarseFlow, uv).rg * 2.0) : vec2(0.0);
    // Clamp base MV to avoid runaway search
    baseMv = clamp(baseMv, vec2(-32.0), vec2(32.0));

    float bestCost = 1e9;
    vec2 bestOff = vec2(0.0);
    // Small bias toward zero / coarse prediction to stabilize flat areas
    for (int dy = -uRadius; dy <= uRadius; ++dy) {
        for (int dx = -uRadius; dx <= uRadius; ++dx) {
            vec2 cand = baseMv + vec2(float(dx), float(dy));
            float cost = patchSad(uv, uv + cand * invSz, invSz) + 0.002 * length(vec2(float(dx), float(dy)));
            if (cost < bestCost) {
                bestCost = cost;
                bestOff = vec2(float(dx), float(dy));
            }
        }
    }

    vec2 center = baseMv + bestOff;
    // Parabolic subpixel refinement in X and Y
    float cL = patchSad(uv, uv + (center + vec2(-1.0, 0.0)) * invSz, invSz);
    float cR = patchSad(uv, uv + (center + vec2( 1.0, 0.0)) * invSz, invSz);
    float cU = patchSad(uv, uv + (center + vec2( 0.0,-1.0)) * invSz, invSz);
    float cD = patchSad(uv, uv + (center + vec2( 0.0, 1.0)) * invSz, invSz);
    float cC = patchSad(uv, uv + center * invSz, invSz);

    float denomX = (cL + cR - 2.0 * cC);
    float denomY = (cU + cD - 2.0 * cC);
    float subX = (denomX > 1e-4) ? clamp(0.5 * (cL - cR) / denomX, -0.5, 0.5) : 0.0;
    float subY = (denomY > 1e-4) ? clamp(0.5 * (cU - cD) / denomY, -0.5, 0.5) : 0.0;

    vec2 finalMv = center + vec2(subX, subY);
    imageStore(uFlowOut, p, vec4(finalMv, 0.0, 0.0));
}
)GLSL";

    // Pass 3: Bilateral flow smoothing + forward/backward consistency + static HUD lock
    static const char kRefineCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uFlowFwd;
layout(binding = 1) uniform sampler2D uFlowBwd;
layout(binding = 2) uniform sampler2D uLumaA;
layout(binding = 3) uniform sampler2D uLumaB;
layout(rgba16f, binding = 0) writeonly uniform image2D uFlowPacked; // rg = smooth fwd MV (in UV units), b = consistency, a = staticMask
uniform ivec2 uSize;

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uSize.x || p.y >= uSize.y) return;
    vec2 invSz = 1.0 / vec2(uSize);
    vec2 uv = (vec2(p) + 0.5) * invSz;

    float lC = texture(uLumaA, uv).r;
    vec2 sumF = vec2(0.0);
    float sumW = 0.0;
    float maxStaticDiff = 0.0;

    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            vec2 nuv = uv + vec2(float(dx), float(dy)) * invSz;
            float lA = texture(uLumaA, nuv).r;
            float lB = texture(uLumaB, nuv).r;
            maxStaticDiff = max(maxStaticDiff, abs(lA - lB));
            float w = exp(-abs(lA - lC) * 18.0);
            sumF += texture(uFlowFwd, nuv).rg * w;
            sumW += w;
        }
    }
    vec2 mvF = (sumW > 1e-4) ? (sumF / sumW) : vec2(0.0);

    // Forward-backward consistency check for occlusion / scene-cut protection
    vec2 mvB = texture(uFlowBwd, uv + mvF * invSz).rg;
    float fbErr = length(mvF + mvB);
    float conf = clamp(1.0 - fbErr * 0.14, 0.0, 1.0);

    // Static HUD / menu pixel lock: only lock truly stationary UI/text pixels
    float staticMask = (maxStaticDiff < 0.004) ? 1.0 : 0.0;
    if (staticMask > 0.5)
    {
        mvF = vec2(0.0);
        conf = 1.0;
    }

    // Store MV in normalized UV space so full-res synthesis is resolution-independent
    imageStore(uFlowPacked, p, vec4(mvF * invSz, conf, staticMask));
}
)GLSL";

    // Pass 4: Bidirectional motion-compensated frame synthesis at phase t in (0, 1)
    static const char kSynthCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;
layout(binding = 0) uniform sampler2D uTexA;      // prev 60Hz frame
layout(binding = 1) uniform sampler2D uTexB;      // cur 60Hz frame
layout(binding = 2) uniform sampler2D uFlowPack;  // rg = UV mv (A->B), b = conf, a = staticMask
layout(rgba8, binding = 0) writeonly uniform image2D uOut;
uniform ivec2 uOutSize;
uniform float uT;

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uOutSize.x || p.y >= uOutSize.y) return;
    vec2 uv = (vec2(p) + 0.5) / vec2(uOutSize);

    vec4 fp = texture(uFlowPack, uv);
    vec2 mv = fp.rg;
    float conf = fp.b;
    float staticMask = fp.a;

    if (staticMask > 0.5)
    {
        // Crisp HUD / menu / static region: no warping
        vec4 cB = texture(uTexB, uv);
        imageStore(uOut, p, cB);
        return;
    }

    vec2 uvA = clamp(uv - uT * mv, vec2(0.0005), vec2(0.9995));
    vec2 uvB = clamp(uv + (1.0 - uT) * mv, vec2(0.0005), vec2(0.9995));

    vec4 cA = texture(uTexA, uvA);
    vec4 cB = texture(uTexB, uvB);

    // Local photometric consistency: if warped samples disagree strongly (disocclusion or scene cut),
    // bias cleanly toward the closer-in-time frame instead of ghosting.
    float colorDiff = length(cA.rgb - cB.rgb);
    float photoConf = clamp(1.0 - (colorDiff - 0.25) * 1.6, 0.0, 1.0);
    float totalConf = conf * photoConf;

    vec4 blended = mix(cA, cB, uT);
    // On low-confidence disocclusions, blend softly instead of hard-snapping to 60Hz
    vec4 fallback = mix(texture(uTexA, uv), texture(uTexB, uv), uT);
    vec4 outC = mix(fallback, blended, totalConf);
    outC.a = 1.0;
    imageStore(uOut, p, outC);
}
)GLSL";

    struct GlApi
    {
        bool loaded = false;
        GLuint(HFG_API *CreateShader)(GLenum) = nullptr;
        void(HFG_API *ShaderSource)(GLuint, GLsizei, const char *const *, const GLint *) = nullptr;
        void(HFG_API *CompileShader)(GLuint) = nullptr;
        void(HFG_API *GetShaderiv)(GLuint, GLenum, GLint *) = nullptr;
        void(HFG_API *GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, char *) = nullptr;
        void(HFG_API *DeleteShader)(GLuint) = nullptr;
        GLuint(HFG_API *CreateProgram)(void) = nullptr;
        void(HFG_API *AttachShader)(GLuint, GLuint) = nullptr;
        void(HFG_API *LinkProgram)(GLuint) = nullptr;
        void(HFG_API *GetProgramiv)(GLuint, GLenum, GLint *) = nullptr;
        void(HFG_API *GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, char *) = nullptr;
        void(HFG_API *DeleteProgram)(GLuint) = nullptr;
        void(HFG_API *UseProgram)(GLuint) = nullptr;
        GLint(HFG_API *GetUniformLocation)(GLuint, const char *) = nullptr;
        void(HFG_API *Uniform1i)(GLint, GLint) = nullptr;
        void(HFG_API *Uniform1f)(GLint, GLfloat) = nullptr;
        void(HFG_API *Uniform2i)(GLint, GLint, GLint) = nullptr;
        void(HFG_API *GenTextures)(GLsizei, GLuint *) = nullptr;
        void(HFG_API *DeleteTextures)(GLsizei, const GLuint *) = nullptr;
        void(HFG_API *ActiveTexture)(GLenum) = nullptr;
        void(HFG_API *BindTexture)(GLenum, GLuint) = nullptr;
        void(HFG_API *TexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
        void(HFG_API *TexParameteri)(GLenum, GLenum, GLint) = nullptr;
        void(HFG_API *BindImageTexture)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum) = nullptr;
        void(HFG_API *DispatchCompute)(GLuint, GLuint, GLuint) = nullptr;
        void(HFG_API *MemoryBarrier)(GLbitfield) = nullptr;
        void(HFG_API *GetIntegerv)(GLenum, GLint *) = nullptr;

        bool init(void *(*getProc)(const char *))
        {
            if (loaded) return true;
#define LOAD_FG(name) name = reinterpret_cast<decltype(name)>(getProc("gl" #name)); if (!name) return false
            LOAD_FG(CreateShader); LOAD_FG(ShaderSource); LOAD_FG(CompileShader);
            LOAD_FG(GetShaderiv); LOAD_FG(GetShaderInfoLog); LOAD_FG(DeleteShader);
            LOAD_FG(CreateProgram); LOAD_FG(AttachShader); LOAD_FG(LinkProgram);
            LOAD_FG(GetProgramiv); LOAD_FG(GetProgramInfoLog); LOAD_FG(DeleteProgram);
            LOAD_FG(UseProgram); LOAD_FG(GetUniformLocation);
            LOAD_FG(Uniform1i); LOAD_FG(Uniform1f); LOAD_FG(Uniform2i);
            LOAD_FG(GenTextures); LOAD_FG(DeleteTextures); LOAD_FG(ActiveTexture);
            LOAD_FG(BindTexture); LOAD_FG(TexStorage2D); LOAD_FG(TexParameteri);
            LOAD_FG(BindImageTexture); LOAD_FG(DispatchCompute); LOAD_FG(MemoryBarrier);
            LOAD_FG(GetIntegerv);
#undef LOAD_FG
            loaded = true;
            return true;
        }
    };

    struct FrameGenState
    {
        GlApi gl;
        bool initTried = false;
        bool ready = false;

        GLuint progLuma = 0, progFlow = 0, progRefine = 0, progSynth = 0;
        GLint uLumaDstSize = -1, uLumaIsLuma = -1;
        GLint uFlowSize = -1, uFlowHasCoarse = -1, uFlowRadius = -1;
        GLint uRefSize = -1;
        GLint uSynthOutSize = -1, uSynthT = -1;

        uint32_t curW = 0, curH = 0;
        uint32_t pyrW[3] = {}, pyrH[3] = {};
        GLuint texLumaA[3] = {}, texLumaB[3] = {};
        GLuint texFlowFwd[3] = {}, texFlowBwd[3] = {};
        GLuint texFlowPack = 0;
        GLuint texOut = 0;

        uint64_t lastSeq = 0;
        bool flowValid = false;
        bool lastDisplayedCur = false;
        std::chrono::steady_clock::time_point lastArrive{};
        double emaPeriodSec = 1.0 / 60.0;

        GLuint compileCs(const char *src, const char *name)
        {
            GLuint sh = gl.CreateShader(kGL_COMPUTE_SHADER);
            gl.ShaderSource(sh, 1, &src, nullptr);
            gl.CompileShader(sh);
            GLint ok = 0;
            gl.GetShaderiv(sh, kGL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[1024] = {};
                gl.GetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[haven-fg] %s shader compile failed: %s\n", name, log);
                gl.DeleteShader(sh);
                return 0;
            }
            GLuint pr = gl.CreateProgram();
            gl.AttachShader(pr, sh);
            gl.LinkProgram(pr);
            gl.DeleteShader(sh);
            gl.GetProgramiv(pr, kGL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[1024] = {};
                gl.GetProgramInfoLog(pr, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[haven-fg] %s program link failed: %s\n", name, log);
                gl.DeleteProgram(pr);
                return 0;
            }
            return pr;
        }

        GLuint makeTex(uint32_t w, uint32_t h, GLenum fmt)
        {
            GLuint t = 0;
            gl.GenTextures(1, &t);
            gl.BindTexture(kGL_TEXTURE_2D, t);
            gl.TexStorage2D(kGL_TEXTURE_2D, 1, fmt, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_LINEAR);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_LINEAR);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
            return t;
        }

        void destroyTargets()
        {
            auto del = [&](GLuint &t) { if (t) { gl.DeleteTextures(1, &t); t = 0; } };
            for (int i = 0; i < 3; ++i)
            {
                del(texLumaA[i]); del(texLumaB[i]);
                del(texFlowFwd[i]); del(texFlowBwd[i]);
            }
            del(texFlowPack);
            del(texOut);
            curW = curH = 0;
            flowValid = false;
        }

        void ensureTargets(uint32_t w, uint32_t h)
        {
            if (curW == w && curH == h && texOut != 0)
                return;
            destroyTargets();
            curW = w;
            curH = h;
            // Pyramid levels: L0 = 1/4 res (fast & clean at 4K/2K), L1 = 1/8, L2 = 1/16
            // At native 640x448, use 1/2, 1/4, 1/8 so flow stays detailed.
            const uint32_t baseDiv = (w >= 1200u) ? 4u : 2u;
            for (int i = 0; i < 3; ++i)
            {
                const uint32_t div = baseDiv << i;
                pyrW[i] = std::max(8u, (w + div - 1u) / div);
                pyrH[i] = std::max(8u, (h + div - 1u) / div);
                texLumaA[i] = makeTex(pyrW[i], pyrH[i], kGL_R16F);
                texLumaB[i] = makeTex(pyrW[i], pyrH[i], kGL_R16F);
                texFlowFwd[i] = makeTex(pyrW[i], pyrH[i], kGL_RG16F);
                texFlowBwd[i] = makeTex(pyrW[i], pyrH[i], kGL_RG16F);
            }
            texFlowPack = makeTex(pyrW[0], pyrH[0], kGL_RGBA16F);
            texOut = makeTex(w, h, kGL_RGBA8);
        }

        bool init(void *(*getProc)(const char *))
        {
            if (initTried) return ready;
            initTried = true;
            if (!gl.init(getProc))
                return false;
            progLuma = compileCs(kLumaCs, "luma");
            progFlow = compileCs(kFlowCs, "flow");
            progRefine = compileCs(kRefineCs, "refine");
            progSynth = compileCs(kSynthCs, "synth");
            if (!progLuma || !progFlow || !progRefine || !progSynth)
                return false;
            uLumaDstSize = gl.GetUniformLocation(progLuma, "uDstSize");
            uLumaIsLuma = gl.GetUniformLocation(progLuma, "uIsLuma");
            uFlowSize = gl.GetUniformLocation(progFlow, "uSize");
            uFlowHasCoarse = gl.GetUniformLocation(progFlow, "uHasCoarse");
            uFlowRadius = gl.GetUniformLocation(progFlow, "uRadius");
            uRefSize = gl.GetUniformLocation(progRefine, "uSize");
            uSynthOutSize = gl.GetUniformLocation(progSynth, "uOutSize");
            uSynthT = gl.GetUniformLocation(progSynth, "uT");
            ready = true;
            std::fprintf(stderr, "[haven-fg] GPU Optical-Flow Frame Generation ready\n");
            return true;
        }

        void computeFlow(GLuint texA, GLuint texB)
        {
            // 1. Build 3-level luma pyramids for A (prev) and B (cur)
            gl.UseProgram(progLuma);
            for (int side = 0; side < 2; ++side)
            {
                GLuint src = (side == 0) ? texA : texB;
                GLuint *pyr = (side == 0) ? texLumaA : texLumaB;
                for (int lv = 0; lv < 3; ++lv)
                {
                    gl.ActiveTexture(kGL_TEXTURE0);
                    gl.BindTexture(kGL_TEXTURE_2D, (lv == 0) ? src : pyr[lv - 1]);
                    gl.BindImageTexture(0, pyr[lv], 0, 0, 0, kGL_WRITE_ONLY, kGL_R16F);
                    gl.Uniform2i(uLumaDstSize, static_cast<GLint>(pyrW[lv]), static_cast<GLint>(pyrH[lv]));
                    gl.Uniform1i(uLumaIsLuma, (lv == 0) ? 0 : 1);
                    gl.DispatchCompute((pyrW[lv] + 15u) / 16u, (pyrH[lv] + 15u) / 16u, 1u);
                    gl.MemoryBarrier(kGL_TEXTURE_FETCH_BARRIER_BIT | kGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                }
            }

            // 2. Hierarchical coarse-to-fine optical flow (forward A->B and backward B->A)
            gl.UseProgram(progFlow);
            for (int dir = 0; dir < 2; ++dir)
            {
                GLuint *lA = (dir == 0) ? texLumaA : texLumaB;
                GLuint *lB = (dir == 0) ? texLumaB : texLumaA;
                GLuint *fl = (dir == 0) ? texFlowFwd : texFlowBwd;
                for (int lv = 2; lv >= 0; --lv)
                {
                    gl.ActiveTexture(kGL_TEXTURE0);
                    gl.BindTexture(kGL_TEXTURE_2D, lA[lv]);
                    gl.ActiveTexture(kGL_TEXTURE1);
                    gl.BindTexture(kGL_TEXTURE_2D, lB[lv]);
                    gl.ActiveTexture(kGL_TEXTURE2);
                    gl.BindTexture(kGL_TEXTURE_2D, (lv < 2) ? fl[lv + 1] : fl[2]);
                    gl.BindImageTexture(0, fl[lv], 0, 0, 0, kGL_WRITE_ONLY, kGL_RG16F);
                    gl.Uniform2i(uFlowSize, static_cast<GLint>(pyrW[lv]), static_cast<GLint>(pyrH[lv]));
                    gl.Uniform1i(uFlowHasCoarse, (lv < 2) ? 1 : 0);
                    gl.Uniform1i(uFlowRadius, (lv == 2) ? 5 : 2);
                    gl.DispatchCompute((pyrW[lv] + 15u) / 16u, (pyrH[lv] + 15u) / 16u, 1u);
                    gl.MemoryBarrier(kGL_TEXTURE_FETCH_BARRIER_BIT | kGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
                }
            }

            // 3. Bilateral smooth + forward-backward occlusion + static HUD lock
            gl.UseProgram(progRefine);
            gl.ActiveTexture(kGL_TEXTURE0); gl.BindTexture(kGL_TEXTURE_2D, texFlowFwd[0]);
            gl.ActiveTexture(kGL_TEXTURE1); gl.BindTexture(kGL_TEXTURE_2D, texFlowBwd[0]);
            gl.ActiveTexture(kGL_TEXTURE2); gl.BindTexture(kGL_TEXTURE_2D, texLumaA[0]);
            gl.ActiveTexture(kGL_TEXTURE3); gl.BindTexture(kGL_TEXTURE_2D, texLumaB[0]);
            gl.BindImageTexture(0, texFlowPack, 0, 0, 0, kGL_WRITE_ONLY, kGL_RGBA16F);
            gl.Uniform2i(uRefSize, static_cast<GLint>(pyrW[0]), static_cast<GLint>(pyrH[0]));
            gl.DispatchCompute((pyrW[0] + 15u) / 16u, (pyrH[0] + 15u) / 16u, 1u);
            gl.MemoryBarrier(kGL_TEXTURE_FETCH_BARRIER_BIT | kGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            flowValid = true;
        }

        GLuint run(void *(*getProc)(const char *), GLuint curTex, GLuint prevTex, uint32_t w, uint32_t h, uint64_t seq)
        {
            const int fgMode = havenGfxSettings().frameGenMode.load(std::memory_order_relaxed);
            if (fgMode <= 0 || prevTex == 0u || prevTex == curTex || w < 64u || h < 64u)
            {
                lastSeq = seq;
                flowValid = false;
                return curTex;
            }
            if (!init(getProc))
                return curTex;

            // Save minimal GL state so raylib/rlgl never sees unexpected bindings
            GLint savedProg = 0, savedActiveTex = kGL_TEXTURE0, savedTex0 = 0;
            gl.GetIntegerv(kGL_CURRENT_PROGRAM, &savedProg);
            gl.GetIntegerv(kGL_ACTIVE_TEXTURE, &savedActiveTex);
            gl.ActiveTexture(kGL_TEXTURE0);
            gl.GetIntegerv(kGL_TEXTURE_BINDING_2D, &savedTex0);

            ensureTargets(w, h);
            // Force GL_LINEAR on prevTex & curTex during flow/synthesis!
            // (When presentFilter == 0, raylib sets GL_NEAREST on frameTex.id every frame,
            // which would break subpixel warping and pyramid downsampling.)
            gl.ActiveTexture(kGL_TEXTURE0);
            gl.BindTexture(kGL_TEXTURE_2D, prevTex);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_LINEAR);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_LINEAR);
            gl.BindTexture(kGL_TEXTURE_2D, curTex);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MIN_FILTER, kGL_LINEAR);
            gl.TexParameteri(kGL_TEXTURE_2D, kGL_TEXTURE_MAG_FILTER, kGL_LINEAR);

            const auto now = std::chrono::steady_clock::now();
            bool seqAdvanced = false;
            if (seq != lastSeq)
            {
                if (lastArrive.time_since_epoch().count() != 0)
                {
                    const double dt = std::chrono::duration<double>(now - lastArrive).count();
                    if (dt > 0.008 && dt < 0.05)
                        emaPeriodSec = emaPeriodSec * 0.85 + dt * 0.15;
                }
                lastArrive = now;
                lastSeq = seq;
                seqAdvanced = true;
                computeFlow(prevTex, curTex);
            }

            GLuint result = curTex;
            if (flowValid)
            {
                const double elapsed = std::chrono::duration<double>(now - lastArrive).count();
                float t = static_cast<float>(std::clamp(elapsed / std::max(emaPeriodSec, 0.008), 0.0, 1.0));
                // Avoid showing the same frame twice in a row when a 60Hz frame arrives slightly late:
                // if the previous host frame already showed curTex (which is now prevTex), nudge t forward.
                if (seqAdvanced && lastDisplayedCur && t < 0.15f)
                {
                    t = (fgMode == 1) ? 0.35f : 0.20f;
                }
                if (t <= 0.02f)
                {
                    result = prevTex;
                    lastDisplayedCur = false;
                }
                else if (t >= 0.98f)
                {
                    result = curTex;
                    lastDisplayedCur = true;
                }
                else
                {
                    gl.UseProgram(progSynth);
                    gl.ActiveTexture(kGL_TEXTURE0); gl.BindTexture(kGL_TEXTURE_2D, prevTex);
                    gl.ActiveTexture(kGL_TEXTURE1); gl.BindTexture(kGL_TEXTURE_2D, curTex);
                    gl.ActiveTexture(kGL_TEXTURE2); gl.BindTexture(kGL_TEXTURE_2D, texFlowPack);
                    gl.BindImageTexture(0, texOut, 0, 0, 0, kGL_WRITE_ONLY, kGL_RGBA8);
                    gl.Uniform2i(uSynthOutSize, static_cast<GLint>(w), static_cast<GLint>(h));
                    gl.Uniform1f(uSynthT, t);
                    gl.DispatchCompute((w + 15u) / 16u, (h + 15u) / 16u, 1u);
                    gl.MemoryBarrier(kGL_TEXTURE_FETCH_BARRIER_BIT);
                    result = texOut;
                    lastDisplayedCur = false;
                }
            }

            gl.ActiveTexture(kGL_TEXTURE0);
            gl.BindTexture(kGL_TEXTURE_2D, static_cast<GLuint>(savedTex0));
            gl.ActiveTexture(static_cast<GLenum>(savedActiveTex));
            gl.UseProgram(static_cast<GLuint>(savedProg));
            return result;
        }
    };

    inline FrameGenState &state()
    {
        static FrameGenState s;
        return s;
    }
} // namespace HavenFrameGenNS
