// haven-local: Screen-Space Ray Tracing (SSGI + Ray-Marched AO / Contact Shadows + SSR)
// Runs on the GS thread's OpenGL 4.3 context using the native hardware Color + Depth surfaces.
// Designed specifically for Haven: Call of the King's reversed-Z PS2 depth buffer and art style.
#pragma once

#include "haven_gl.h"
#include "haven_gfx_settings.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace HavenSsrtNS
{
    // Pass 1: Half-res Screen-Space Ray Tracing (SSGI + RTAO + SSR)
    static const char kSsrtTraceCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0) uniform sampler2D uColor;
layout(binding = 1) uniform sampler2D uDepth;
layout(rgba16f, binding = 0) writeonly uniform image2D uOutGiAo; // rgb = GI bounce, a = AO visibility
layout(rgba16f, binding = 1) writeonly uniform image2D uOutSsr;  // rgb = reflection, a = reflection weight
layout(rgba16f, binding = 2) writeonly uniform image2D uOutNorm; // rgb = view normal, a = linear depth

uniform ivec2 uHalfSize;
uniform vec4 uDepthUvRect; // xy = uvOffset, zw = uvScale (maps [0,1] present UV -> texDepth UV)
uniform vec2 uProjScale;   // tan(fovX/2), tan(fovY/2)
uniform int uMode;         // 1 = Low, 2 = High
uniform int uFrame;

const float PI = 3.14159265;

float sampleRawDepth(vec2 uv) {
    vec2 duv = uDepthUvRect.xy + clamp(uv, vec2(0.001), vec2(0.999)) * uDepthUvRect.zw;
    return texture(uDepth, duv).r;
}

float linearizePs2Depth(float d) {
    // PS2 reversed-Z: d in (0, 1], 0 = sky/far, 1 = near camera
    return 1.0 / max(d, 1e-4);
}

vec3 getViewPos(vec2 uv, float d) {
    float z = linearizePs2Depth(d);
    vec2 ndc = uv * 2.0 - 1.0;
    return vec3(ndc.x * uProjScale.x * z, ndc.y * uProjScale.y * z, z);
}

vec2 projectToUv(vec3 p) {
    vec2 ndc = p.xy / (uProjScale * max(p.z, 1e-4));
    return ndc * 0.5 + 0.5;
}

// Edge-preserving view-space normal reconstruction from depth (no silhouette halos)
vec3 reconstructNormal(vec2 uv, vec3 P, vec2 texel) {
    float dL = sampleRawDepth(uv - vec2(texel.x, 0.0));
    float dR = sampleRawDepth(uv + vec2(texel.x, 0.0));
    float dU = sampleRawDepth(uv - vec2(0.0, texel.y));
    float dD = sampleRawDepth(uv + vec2(0.0, texel.y));

    vec3 PL = getViewPos(uv - vec2(texel.x, 0.0), dL);
    vec3 PR = getViewPos(uv + vec2(texel.x, 0.0), dR);
    vec3 PU = getViewPos(uv - vec2(0.0, texel.y), dU);
    vec3 PD = getViewPos(uv + vec2(0.0, texel.y), dD);

    vec3 dPdx = (abs(PR.z - P.z) < abs(P.z - PL.z)) ? (PR - P) : (P - PL);
    vec3 dPdy = (abs(PD.z - P.z) < abs(P.z - PU.z)) ? (PD - P) : (P - PU);

    vec3 N = cross(dPdy, dPdx);
    float len = length(N);
    if (len < 1e-8) return vec3(0.0, 0.0, -1.0);
    N /= len;
    // Ensure normal faces the camera (view ray points +Z, so camera-facing normal has N.z < 0)
    if (N.z > 0.0) N = -N;
    return N;
}

// Static 4x4 spatial interleaved gradient noise (zero temporal boiling / grain)
float ignStatic(vec2 p) {
    return fract(52.9829189 * fract(0.06711056 * p.x + 0.00583715 * p.y));
}

void buildOrthonormalBasis(vec3 N, out vec3 T, out vec3 B) {
    vec3 up = (abs(N.z) < 0.999) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    T = normalize(cross(up, N));
    B = cross(N, T);
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uHalfSize.x || p.y >= uHalfSize.y) return;

    vec2 invSz = 1.0 / vec2(uHalfSize);
    vec2 uv = (vec2(p) + 0.5) * invSz;
    float rawD = sampleRawDepth(uv);

    // Skip skybox / far plane and flat HUD depth extremes
    if (rawD <= 0.00045 || rawD >= 0.9998) {
        imageStore(uOutGiAo, p, vec4(0.0, 0.0, 0.0, 1.0));
        imageStore(uOutSsr,  p, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(uOutNorm, p, vec4(0.0, 0.0, -1.0, 0.0));
        return;
    }

    vec3 P = getViewPos(uv, rawD);
    vec3 N = reconstructNormal(uv, P, invSz);
    vec3 V = normalize(-P); // toward camera

    imageStore(uOutNorm, p, vec4(N, P.z));

    vec3 T, B;
    buildOrthonormalBasis(N, T, B);

    // 1. Stratified Ray-Marched SSGI + RTAO (smooth, zero temporal grain)
    int numRays  = (uMode >= 2) ? 6 : 4;
    int numSteps = (uMode >= 2) ? 8 : 6;
    float spatialJitter = ignStatic(vec2(p));
    float elevJitter = fract(spatialJitter * 1.6180339 + 0.25);

    // World-relative ray reach scales gracefully with view depth
    float maxDist = clamp(P.z * 0.22, 0.8, 110.0);
    float baseThickness = clamp(P.z * 0.06, 0.18, 20.0);

    vec3 giAccum = vec3(0.0);
    float occAccum = 0.0;

    for (int r = 0; r < numRays; ++r) {
        // Evenly stratified azimuth + cosine-weighted elevation (no random clumping)
        float u1 = (float(r) + spatialJitter) / float(numRays);
        float u2 = fract((float(r) * 0.6180339) + elevJitter);
        float phi = 2.0 * PI * u1;
        float cosTheta = sqrt(clamp(1.0 - 0.85 * u2, 0.15, 0.98));
        float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));

        vec3 localDir = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
        vec3 rayDir = normalize(T * localDir.x + B * localDir.y + N * localDir.z);

        // Bias start position slightly along normal to prevent self-intersection
        vec3 rayOrigin = P + N * (P.z * 0.005 + 0.025);

        bool hit = false;
        float hitDistNorm = 1.0;
        vec2 hitUv = uv;

        for (int s = 1; s <= numSteps; ++s) {
            float frac = (float(s) - 0.4 + 0.5 * spatialJitter) / float(numSteps);
            // Quadratic spacing: dense near contact shadows, broader for GI bounce
            float dist = maxDist * (frac * frac);
            vec3 sampleP = rayOrigin + rayDir * dist;
            if (sampleP.z <= 0.05) break;

            vec2 suv = projectToUv(sampleP);
            if (suv.x < 0.002 || suv.x > 0.998 || suv.y < 0.002 || suv.y > 0.998) break;

            float sd = sampleRawDepth(suv);
            if (sd <= 0.00045) continue;

            float sceneZ = linearizePs2Depth(sd);
            float dz = sampleP.z - sceneZ;
            float thick = baseThickness * (0.6 + 1.4 * frac);

            if (dz > 0.0 && dz < thick) {
                hit = true;
                hitDistNorm = frac;
                hitUv = suv;
                break;
            }
        }

        if (hit) {
            // Distance-attenuated ambient occlusion (strongest for close contact)
            float aoWeight = pow(1.0 - hitDistNorm, 1.45);
            occAccum += aoWeight;

            // Gather bounce radiance from hit surface
            vec3 hitCol = texture(uColor, hitUv).rgb;
            float luma = dot(hitCol, vec3(0.299, 0.587, 0.114));
            vec3 radiance = hitCol * (0.60 + 0.70 * smoothstep(0.18, 0.95, luma));
            giAccum += radiance * (1.0 - 0.55 * hitDistNorm);
        }
    }

    float invRays = 1.0 / float(numRays);
    float ao = clamp(1.0 - occAccum * invRays * 0.85, 0.25, 1.0);
    vec3 gi = giAccum * invRays;

    // 2. Clean Screen-Space Reflections (SSR) — focused on water, metal & glossy horizontal surfaces
    vec3 reflDir = reflect(-V, N);
    vec3 ssrCol = vec3(0.0);
    float ssrWeight = 0.0;

    float NdotV = clamp(dot(N, V), 0.0, 1.0);
    float fresnel = 0.04 + 0.96 * pow(1.0 - NdotV, 4.5);
    float upFacing = smoothstep(0.65, 0.92, abs(N.y));
    vec3 selfCol = texture(uColor, uv).rgb;
    float selfLuma = dot(selfCol, vec3(0.299, 0.587, 0.114));
    // Strongest on water/ice/metal; avoid noisy reflections on matte grass/dirt
    float waterHint = smoothstep(0.03, 0.16, selfCol.b - 0.5 * (selfCol.r + selfCol.g)) * upFacing;
    float metalHint = smoothstep(0.55, 0.92, selfLuma) * (1.0 - smoothstep(0.15, 0.35, max(selfCol.g - selfCol.r, selfCol.g - selfCol.b))) * upFacing;
    float gloss = clamp(0.45 * waterHint + 0.25 * metalHint + 0.06 * upFacing * fresnel, 0.0, 0.65);

    if (reflDir.z > -0.65 && gloss > 0.08) {
        int ssrSteps = (uMode >= 2) ? 14 : 9;
        float ssrMaxDist = clamp(P.z * 0.65, 2.0, 260.0);
        vec3 ssrOrigin = P + N * (P.z * 0.006 + 0.03);
        float prevFrac = 0.0;
        bool ssrHit = false;
        vec2 ssrHitUv = uv;
        float ssrHitFrac = 1.0;

        for (int s = 1; s <= ssrSteps; ++s) {
            float frac = (float(s) - 0.5 + 0.5 * spatialJitter) / float(ssrSteps);
            float dist = ssrMaxDist * (frac * frac);
            vec3 sp = ssrOrigin + reflDir * dist;
            if (sp.z <= 0.05) break;

            vec2 suv = projectToUv(sp);
            if (suv.x < 0.002 || suv.x > 0.998 || suv.y < 0.002 || suv.y > 0.998) break;

            float sd = sampleRawDepth(suv);
            if (sd <= 0.00045) {
                prevFrac = frac;
                continue;
            }
            float sceneZ = linearizePs2Depth(sd);
            float dz = sp.z - sceneZ;
            float thick = clamp(sceneZ * 0.075, 0.25, 28.0);
            if (dz > 0.0 && dz < thick) {
                // 2-step binary search refinement for crisp reflection edges
                float lo = prevFrac, hi = frac;
                for (int b = 0; b < 2; ++b) {
                    float mid = 0.5 * (lo + hi);
                    vec3 mp = ssrOrigin + reflDir * (ssrMaxDist * mid * mid);
                    vec2 muv = projectToUv(mp);
                    float md = sampleRawDepth(muv);
                    if (md > 0.00045 && (mp.z - linearizePs2Depth(md)) > 0.0) {
                        hi = mid;
                        suv = muv;
                    } else {
                        lo = mid;
                    }
                }
                ssrHit = true;
                ssrHitUv = suv;
                ssrHitFrac = hi;
                break;
            }
            prevFrac = frac;
        }

        if (ssrHit) {
            vec2 edge = smoothstep(vec2(0.0), vec2(0.08), ssrHitUv) * smoothstep(vec2(1.0), vec2(0.92), ssrHitUv);
            float edgeFade = edge.x * edge.y;
            float distFade = 1.0 - smoothstep(0.55, 1.0, ssrHitFrac);
            ssrCol = texture(uColor, ssrHitUv).rgb;
            ssrWeight = clamp(gloss * (0.28 + 0.72 * fresnel) * edgeFade * distFade, 0.0, 0.55);
        }
    }

    imageStore(uOutGiAo, p, vec4(gi, ao));
    imageStore(uOutSsr,  p, vec4(ssrCol, ssrWeight));
}
)GLSL";

    // Pass 2: Fast separable edge-aware joint bilateral denoiser (7-tap H + 7-tap V = 14 taps vs 50)
    static const char kSsrtDenoiseCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0) uniform sampler2D uInGiAo;
layout(binding = 1) uniform sampler2D uInSsr;
layout(binding = 2) uniform sampler2D uNormDepth;
layout(rgba16f, binding = 0) writeonly uniform image2D uOutGiAo;
layout(rgba16f, binding = 1) writeonly uniform image2D uOutSsr;

uniform ivec2 uHalfSize;
uniform ivec2 uDir; // (1,0) for horizontal pass, (0,1) for vertical pass

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uHalfSize.x || p.y >= uHalfSize.y) return;

    vec2 invSz = 1.0 / vec2(uHalfSize);
    vec2 uv = (vec2(p) + 0.5) * invSz;

    vec4 ndC = texture(uNormDepth, uv);
    float zC = ndC.a;
    if (zC <= 0.0) {
        imageStore(uOutGiAo, p, vec4(0.0, 0.0, 0.0, 1.0));
        imageStore(uOutSsr,  p, vec4(0.0, 0.0, 0.0, 0.0));
        return;
    }
    vec3 nC = ndC.rgb;

    const float kW[3] = float[3](0.36, 0.24, 0.08);
    vec2 stepUv = vec2(uDir) * invSz;
    vec4 sumGiAo = vec4(0.0);
    vec4 sumSsr  = vec4(0.0);
    float sumW   = 0.0;

    for (int d = -2; d <= 2; ++d) {
        vec2 nuv = clamp(uv + float(d) * stepUv, vec2(0.001), vec2(0.999));
        vec4 nd = texture(uNormDepth, nuv);
        if (nd.a <= 0.0) continue;

        float wSp = kW[abs(d)];
        float zDiff = abs(nd.a - zC) / max(zC * 0.08, 0.06);
        float wZ = exp(-zDiff * zDiff);
        float wN = pow(max(dot(nC, nd.rgb), 0.0), 4.0);
        float w = wSp * wZ * wN;

        sumGiAo += texture(uInGiAo, nuv) * w;
        sumSsr  += texture(uInSsr, nuv) * w;
        sumW    += w;
    }

    if (sumW > 1e-4) {
        imageStore(uOutGiAo, p, sumGiAo / sumW);
        imageStore(uOutSsr,  p, sumSsr  / sumW);
    } else {
        imageStore(uOutGiAo, p, texture(uInGiAo, uv));
        imageStore(uOutSsr,  p, texture(uInSsr,  uv));
    }
}
)GLSL";

    // Pass 3: Full-res composite of denoised SSGI + RTAO + SSR onto final presentation texture
    static const char kSsrtCompositeCs[] = R"GLSL(#version 430 core
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0) uniform sampler2D uSrcColor;
layout(binding = 1) uniform sampler2D uGiAo;
layout(binding = 2) uniform sampler2D uSsr;
layout(binding = 3) uniform sampler2D uDepth;
layout(rgba8, binding = 0) writeonly uniform image2D uDstColor;

uniform ivec2 uFullSize;
uniform vec4 uDepthUvRect;
uniform int uMode;

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= uFullSize.x || p.y >= uFullSize.y) return;

    vec2 uv = (vec2(p) + 0.5) / vec2(uFullSize);
    vec4 base = texture(uSrcColor, uv);

    vec2 duv = uDepthUvRect.xy + uv * uDepthUvRect.zw;
    float rawD = texture(uDepth, duv).r;

    // Leave skybox, 2D menus, and HUD completely untouched
    if (rawD <= 0.00045 || rawD >= 0.9998) {
        imageStore(uDstColor, p, base);
        return;
    }

    vec4 giao = texture(uGiAo, uv);
    vec4 ssr  = texture(uSsr,  uv);

    float aoStrength  = (uMode >= 2) ? 0.54 : 0.38;
    float giStrength  = (uMode >= 2) ? 0.42 : 0.28;
    float ssrStrength = (uMode >= 2) ? 0.90 : 0.65;

    // 1. Grounded RTAO contact shadows (preserve bright highlights so lights/torches don't dim)
    float luma = dot(base.rgb, vec3(0.299, 0.587, 0.114));
    float aoProtect = 1.0 - smoothstep(0.68, 0.98, luma) * 0.60;
    float aoTerm = mix(1.0, giao.a, aoStrength * aoProtect);
    vec3 col = base.rgb * aoTerm;

    // 2. Indirect SSGI color bounce modulated by surface albedo (rich indirect color bleed)
    vec3 albedoTint = mix(vec3(0.42), base.rgb, 0.68);
    col += giao.rgb * albedoTint * giStrength;

    // 3. Screen-Space Reflections
    float reflBlend = clamp(ssr.a * ssrStrength, 0.0, 0.58);
    col = mix(col, max(col, ssr.rgb), reflBlend * 0.60);
    col = mix(col, ssr.rgb, reflBlend * 0.40);

    // Gentle highlight shoulder to prevent clipping
    col = col / (1.0 + max(col - vec3(0.88), vec3(0.0)) * 0.45);

    imageStore(uDstColor, p, vec4(clamp(col, 0.0, 1.0), base.a));
}
)GLSL";

    struct SsrtState
    {
        bool initTried = false;
        bool ready = false;

        GLuint progTrace = 0, progDenoise = 0, progComposite = 0;
        GLint uTraceHalfSize = -1, uTraceDepthRect = -1, uTraceProjScale = -1, uTraceMode = -1, uTraceFrame = -1;
        GLint uDenHalfSize = -1, uDenDir = -1;
        GLint uCompFullSize = -1, uCompDepthRect = -1, uCompMode = -1;

        uint32_t fullW = 0, fullH = 0;
        uint32_t halfW = 0, halfH = 0;
        GLuint texSrcCopy = 0;
        GLuint texGiAo[2] = {0, 0};
        GLuint texSsr[2]  = {0, 0};
        GLuint texNorm    = 0;
        int frameCounter  = 0;

        static constexpr GLenum kGL_RGBA16F = 0x881A;

        GLuint compileCs(HavenGL &gl, const char *src, const char *name)
        {
            GLuint sh = gl.CreateShader(HGL_COMPUTE_SHADER);
            gl.ShaderSource(sh, 1, &src, nullptr);
            gl.CompileShader(sh);
            GLint ok = 0;
            gl.GetShaderiv(sh, HGL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[1024] = {};
                gl.GetShaderInfoLog(sh, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[haven-rt] %s shader compile failed: %s\n", name, log);
                gl.DeleteShader(sh);
                return 0;
            }
            GLuint pr = gl.CreateProgram();
            gl.AttachShader(pr, sh);
            gl.LinkProgram(pr);
            gl.DeleteShader(sh);
            gl.GetProgramiv(pr, HGL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[1024] = {};
                gl.GetProgramInfoLog(pr, sizeof(log) - 1, nullptr, log);
                std::fprintf(stderr, "[haven-rt] %s program link failed: %s\n", name, log);
                gl.DeleteProgram(pr);
                return 0;
            }
            return pr;
        }

        GLuint makeTex(HavenGL &gl, uint32_t w, uint32_t h, GLenum fmt)
        {
            GLuint t = 0;
            gl.GenTextures(1, &t);
            gl.BindTexture(HGL_TEXTURE_2D, t);
            gl.TexStorage2D(HGL_TEXTURE_2D, 1, fmt, static_cast<GLsizei>(w), static_cast<GLsizei>(h));
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_LINEAR);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_LINEAR);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_S, HGL_CLAMP_TO_EDGE);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_WRAP_T, HGL_CLAMP_TO_EDGE);
            return t;
        }

        void destroyTargets(HavenGL &gl)
        {
            auto del = [&](GLuint &t) { if (t) { gl.DeleteTextures(1, &t); t = 0; } };
            del(texSrcCopy);
            del(texGiAo[0]); del(texGiAo[1]);
            del(texSsr[0]);  del(texSsr[1]);
            del(texNorm);
            fullW = fullH = halfW = halfH = 0;
        }

        bool init(HavenGL &gl)
        {
            if (initTried) return ready;
            initTried = true;
            progTrace     = compileCs(gl, kSsrtTraceCs,     "ssrt_trace");
            progDenoise   = compileCs(gl, kSsrtDenoiseCs,   "ssrt_denoise");
            progComposite = compileCs(gl, kSsrtCompositeCs, "ssrt_composite");
            if (!progTrace || !progDenoise || !progComposite)
                return false;

            uTraceHalfSize  = gl.GetUniformLocation(progTrace, "uHalfSize");
            uTraceDepthRect = gl.GetUniformLocation(progTrace, "uDepthUvRect");
            uTraceProjScale = gl.GetUniformLocation(progTrace, "uProjScale");
            uTraceMode      = gl.GetUniformLocation(progTrace, "uMode");
            uTraceFrame     = gl.GetUniformLocation(progTrace, "uFrame");

            uDenHalfSize    = gl.GetUniformLocation(progDenoise, "uHalfSize");
            uDenDir         = gl.GetUniformLocation(progDenoise, "uDir");

            uCompFullSize   = gl.GetUniformLocation(progComposite, "uFullSize");
            uCompDepthRect  = gl.GetUniformLocation(progComposite, "uDepthUvRect");
            uCompMode       = gl.GetUniformLocation(progComposite, "uMode");

            ready = true;
            std::fprintf(stderr, "[haven-rt] Screen-Space Ray Tracing (SSGI + RTAO + SSR) ready\n");
            return true;
        }

        GLuint prepareSrcTex(HavenGL &gl, uint32_t w, uint32_t h)
        {
            if (fullW != w || fullH != h || texSrcCopy == 0u)
            {
                destroyTargets(gl);
                fullW = w;
                fullH = h;
                // Trace & denoise at ~1/3 res on high render scales (>= 1200px wide), 1/2 res at native PS2 res
                const uint32_t div = (w >= 1200u) ? 3u : 2u;
                halfW = std::max(8u, (w + div - 1u) / div);
                halfH = std::max(8u, (h + div - 1u) / div);
                texSrcCopy = makeTex(gl, fullW, fullH, HGL_RGBA8);
                texGiAo[0] = makeTex(gl, halfW, halfH, kGL_RGBA16F);
                texGiAo[1] = makeTex(gl, halfW, halfH, kGL_RGBA16F);
                texSsr[0]  = makeTex(gl, halfW, halfH, kGL_RGBA16F);
                texSsr[1]  = makeTex(gl, halfW, halfH, kGL_RGBA16F);
                texNorm    = makeTex(gl, halfW, halfH, kGL_RGBA16F);
                gl.BindTexture(HGL_TEXTURE_2D, 0);
            }
            return texSrcCopy;
        }

        // Runs SSRT reading color from texSrcCopy and depth from texDepth, writing final result to dstPresentTex.
        void run(HavenGL &gl, GLuint dstPresentTex, GLuint texDepth,
                 uint32_t presW, uint32_t presH,
                 float depthUvOffX, float depthUvOffY, float depthUvScaleX, float depthUvScaleY,
                 int mode)
        {
            if (mode <= 0 || texDepth == 0u || texSrcCopy == 0u || !ready)
                return;

            // Ensure depth texture samples the depth component cleanly
            gl.ActiveTexture(HGL_TEXTURE1);
            gl.BindTexture(HGL_TEXTURE_2D, texDepth);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_DEPTH_STENCIL_TEXTURE_MODE, HGL_DEPTH_COMPONENT);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MIN_FILTER, HGL_NEAREST);
            gl.TexParameteri(HGL_TEXTURE_2D, HGL_TEXTURE_MAG_FILTER, HGL_NEAREST);

            const float aspect = static_cast<float>(presW) / static_cast<float>(std::max(1u, presH));
            const float tanHalfFovY = 0.5543f; // ~58 deg vertical FOV (Haven default)
            const float tanHalfFovX = tanHalfFovY * aspect;

            // 1. Half-res SSRT trace (SSGI + RTAO + SSR)
            gl.UseProgram(progTrace);
            gl.ActiveTexture(HGL_TEXTURE0); gl.BindTexture(HGL_TEXTURE_2D, texSrcCopy);
            gl.ActiveTexture(HGL_TEXTURE1); gl.BindTexture(HGL_TEXTURE_2D, texDepth);
            gl.BindImageTexture(0, texGiAo[0], 0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
            gl.BindImageTexture(1, texSsr[0],  0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
            gl.BindImageTexture(2, texNorm,    0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
            gl.Uniform2i(uTraceHalfSize, static_cast<GLint>(halfW), static_cast<GLint>(halfH));
            gl.Uniform4f(uTraceDepthRect, depthUvOffX, depthUvOffY, depthUvScaleX, depthUvScaleY);
            gl.Uniform2f(uTraceProjScale, tanHalfFovX, tanHalfFovY);
            gl.Uniform1i(uTraceMode, mode);
            gl.Uniform1i(uTraceFrame, frameCounter++);
            gl.DispatchCompute((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1u);
            gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

            // 2. Two-stage separable edge-aware bilateral denoise (stride 1 H+V -> stride 2 H+V)
            // Removes all ray grain while keeping object silhouettes razor sharp.
            gl.UseProgram(progDenoise);
            gl.ActiveTexture(HGL_TEXTURE0 + 2); gl.BindTexture(HGL_TEXTURE_2D, texNorm);
            gl.Uniform2i(uDenHalfSize, static_cast<GLint>(halfW), static_cast<GLint>(halfH));

            const int strides[2] = {1, 2};
            for (int st = 0; st < 2; ++st)
            {
                const int sd = strides[st];
                // Horizontal [0] -> [1]
                gl.ActiveTexture(HGL_TEXTURE0); gl.BindTexture(HGL_TEXTURE_2D, texGiAo[0]);
                gl.ActiveTexture(HGL_TEXTURE1); gl.BindTexture(HGL_TEXTURE_2D, texSsr[0]);
                gl.BindImageTexture(0, texGiAo[1], 0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
                gl.BindImageTexture(1, texSsr[1],  0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
                gl.Uniform2i(uDenDir, sd, 0);
                gl.DispatchCompute((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1u);
                gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

                // Vertical [1] -> [0]
                gl.ActiveTexture(HGL_TEXTURE0); gl.BindTexture(HGL_TEXTURE_2D, texGiAo[1]);
                gl.ActiveTexture(HGL_TEXTURE1); gl.BindTexture(HGL_TEXTURE_2D, texSsr[1]);
                gl.BindImageTexture(0, texGiAo[0], 0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
                gl.BindImageTexture(1, texSsr[0],  0, HGL_FALSE, 0, HGL_WRITE_ONLY, kGL_RGBA16F);
                gl.Uniform2i(uDenDir, 0, sd);
                gl.DispatchCompute((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1u);
                gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
            }

            // 3. Full-res composite -> dstPresentTex
            gl.UseProgram(progComposite);
            gl.ActiveTexture(HGL_TEXTURE0);     gl.BindTexture(HGL_TEXTURE_2D, texSrcCopy);
            gl.ActiveTexture(HGL_TEXTURE1);     gl.BindTexture(HGL_TEXTURE_2D, texGiAo[0]);
            gl.ActiveTexture(HGL_TEXTURE0 + 2); gl.BindTexture(HGL_TEXTURE_2D, texSsr[0]);
            gl.ActiveTexture(HGL_TEXTURE0 + 3); gl.BindTexture(HGL_TEXTURE_2D, texDepth);
            gl.BindImageTexture(0, dstPresentTex, 0, HGL_FALSE, 0, HGL_WRITE_ONLY, HGL_RGBA8);
            gl.Uniform2i(uCompFullSize, static_cast<GLint>(presW), static_cast<GLint>(presH));
            gl.Uniform4f(uCompDepthRect, depthUvOffX, depthUvOffY, depthUvScaleX, depthUvScaleY);
            gl.Uniform1i(uCompMode, mode);
            gl.DispatchCompute((presW + 15u) / 16u, (presH + 15u) / 16u, 1u);
            gl.MemoryBarrier(HGL_TEXTURE_FETCH_BARRIER_BIT | HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

            gl.ActiveTexture(HGL_TEXTURE0);
        }
    };
} // namespace HavenSsrtNS
