// haven-local: View distance, planetary terrain streaming, actor draw cull, LOD & fog hooks.
// Scales PS2 draw limits cleanly using HavenGfxSettings (0.5x .. 10.0x) while keeping
// zNear unchanged (preserving D32_SFLOAT depth precision) and keeping actor culling decoupled from AI.
#pragma once

#include "haven_gfx_settings.h"
#include "haven_exact_save.inl" // haven-local: saves remember the exact spot
#include "haven_widescreen.inl" // haven-local (Item #15): camera aspect (Hor+) + 2D HUD squeeze
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{
    inline float havenVdReadF32(const uint8_t *rdram, uint32_t addr)
    {
        float v = 0.0f;
        std::memcpy(&v, rdram + (addr & 0x03FFFFFFu), 4);
        return v;
    }

    inline void havenVdWriteF32(uint8_t *rdram, uint32_t addr, float v)
    {
        std::memcpy(rdram + (addr & 0x03FFFFFFu), &v, 4);
    }

    // haven-local: PC "SMOOTH CAMERA" (CAMERA OPTIONS page; 2026-12-11).
    // The on-foot orbit limiter below addresses direction-dependent speed. For residual step variation at
    // a steady 60 fps, this filter evens out only the DRAWN camera (rotation and position): NuCameraSetEx gets a filtered copy of
    // NUCAMERA::mtx and the original is put back afterwards, so collision, aiming, AI and sound keep the game's camera.
    // NUCAMERA::mtx = the camera's world matrix (rows 0-2 axes, row 3 position; on foot row 3 = camera sphere 0x527798).
    // PS2X_SMOOTH_CAMERA=0/1/2/3 overrides the menu setting. [haven-smooth] log line every 10 s while on.
    inline void havenQNorm(float q[4])
    {
        const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        const float k = l > 1e-8f ? 1.0f / l : 0.0f;
        for (int i = 0; i < 4; ++i) q[i] *= k;
        if (l <= 1e-8f) q[3] = 1.0f;
    }
    inline void havenQMul(const float a[4], const float b[4], float r[4])
    {
        const float x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
        const float y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
        const float z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
        const float ww = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
        r[0] = x; r[1] = y; r[2] = z; r[3] = ww;
    }
    inline float havenQAngleDeg(const float r[4])
    {
        return 2.0f * std::acos(std::min(1.0f, std::fabs(r[3]))) * 57.2957795f;
    }
    // m = 3x3 row-major with orthonormal rows
    inline void havenQFromM(const float m[9], float q[4])
    {
        const float tr = m[0] + m[4] + m[8];
        if (tr > 0.0f)
        {
            const float s = std::sqrt(tr + 1.0f) * 2.0f;
            q[3] = 0.25f * s; q[0] = (m[7] - m[5]) / s; q[1] = (m[2] - m[6]) / s; q[2] = (m[3] - m[1]) / s;
        }
        else if (m[0] > m[4] && m[0] > m[8])
        {
            const float s = std::sqrt(1.0f + m[0] - m[4] - m[8]) * 2.0f;
            q[3] = (m[7] - m[5]) / s; q[0] = 0.25f * s; q[1] = (m[1] + m[3]) / s; q[2] = (m[2] + m[6]) / s;
        }
        else if (m[4] > m[8])
        {
            const float s = std::sqrt(1.0f + m[4] - m[0] - m[8]) * 2.0f;
            q[3] = (m[2] - m[6]) / s; q[0] = (m[1] + m[3]) / s; q[1] = 0.25f * s; q[2] = (m[5] + m[7]) / s;
        }
        else
        {
            const float s = std::sqrt(1.0f + m[8] - m[0] - m[4]) * 2.0f;
            q[3] = (m[3] - m[1]) / s; q[0] = (m[2] + m[6]) / s; q[1] = (m[5] + m[7]) / s; q[2] = 0.25f * s;
        }
        havenQNorm(q);
    }
    inline void havenMFromQ(const float q[4], float m[9])
    {
        const float x = q[0], y = q[1], z = q[2], ww = q[3];
        m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * ww);     m[2] = 2 * (x * z + y * ww);
        m[3] = 2 * (x * y + z * ww);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * ww);
        m[6] = 2 * (x * z - y * ww);     m[7] = 2 * (y * z + x * ww);     m[8] = 1 - 2 * (x * x + y * y);
    }
    inline int havenSmoothCamLevel()
    {
        static const int env = []() { const char *e = std::getenv("PS2X_SMOOTH_CAMERA"); return e ? std::clamp(std::atoi(e), 0, 3) : -1; }();
        return env >= 0 ? env : std::clamp(havenGfxSettings().smoothCamera.load(std::memory_order_relaxed), 0, 3);
    }
    // Returns true if NUCAMERA::mtx was replaced; `saved` then holds the original 16 floats to put back.
    // Haven sets one NUCAMERA (0x1f6f120) ~27 times per frame: the main view, copies of it with another origin
    // (same rotation, different row 3) and unrelated views (shadow, reflection...). So: the rotation of the main view is
    // measured once per frame and filtered; every call that frame with exactly that rotation gets the filtered rotation
    // and its own row 3 plus the same position correction. Other views are untouched. The main view is found from the on-foot
    // camera sphere (0x527798, row 3 matches it), then followed from frame to frame by its rotation.
    inline bool havenSmoothCamApply(uint8_t *rdram, uint32_t camAddr, float saved[16])
    {
        struct Track
        {
            bool tracking = false, measured = false;
            uint32_t frame = 0, lastMeasured = 0;
            float raw[4] = {0, 0, 0, 1};      // main view rotation as the game set it this frame
            float lastRaw[4] = {0, 0, 0, 1};  // ... last measured frame
            float out[4] = {0, 0, 0, 1};      // filtered rotation drawn this frame
            float hq[6][4] = {};
            int hist = 0;
            float hp[6][3] = {};          // positions of the measured call, last 6 frames
            int phist = 0;
            float dpos[3] = {0, 0, 0};    // filtered minus game position this frame, added to every matching call
        };
        static Track T;
        static uint32_t calls = 0, applied = 0, frames = 0, seeds = 0, restarts = 0, rejected = 0, lost = 0;
        static auto lastLog = std::chrono::steady_clock::now();
        const int level = havenSmoothCamLevel();
        if (level == 0 || camAddr < 0x10000u || camAddr >= 0x03FFFF00u)
        {
            if (level == 0)
                T.tracking = false;
            return false;
        }
        uint32_t frame = 0;
        std::memcpy(&frame, rdram + 0x6361ACu, 4); // game frame counter
        float in[16];
        std::memcpy(in, rdram + (camAddr & 0x03FFFFFFu), sizeof(in));
        ++calls;
        const float sx = havenVdReadF32(rdram, 0x527798u), sy = havenVdReadF32(rdram, 0x52779Cu), sz = havenVdReadF32(rdram, 0x5277A0u);
        const float sd = std::sqrt((in[12] - sx) * (in[12] - sx) + (in[13] - sy) * (in[13] - sy) + (in[14] - sz) * (in[14] - sz));
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastLog > std::chrono::seconds(10))
            {
                lastLog = now;
                std::fprintf(stderr, "[haven-smooth] level %d | 10 s: calls %u frames measured %u calls smoothed %u | found via camera sphere %u, "
                                     "restarts %u, lost %u, rejected %u | tracking %d\n",
                             level, calls, frames, applied, seeds, restarts, lost, rejected, T.tracking ? 1 : 0);
                calls = applied = frames = seeds = restarts = rejected = lost = 0;
            }
        }
        if (frame != T.frame)
        {
            T.frame = frame;
            T.measured = false;
            if (T.tracking && frame - T.lastMeasured > 30u)
            {
                T.tracking = false; // main view not seen for half a second: wait for the camera sphere again
                ++lost;
            }
        }
        // Rotation (orthonormal rows; a mirrored matrix has its 3rd axis flipped in and out).
        for (float f : in)
            if (!std::isfinite(f)) { ++rejected; return false; }
        float m[9], len[3];
        for (int r = 0; r < 3; ++r)
        {
            len[r] = std::sqrt(in[r * 4] * in[r * 4] + in[r * 4 + 1] * in[r * 4 + 1] + in[r * 4 + 2] * in[r * 4 + 2]);
            if (len[r] < 1e-3f || len[r] > 1e3f) { ++rejected; return false; }
            for (int c = 0; c < 3; ++c) m[r * 3 + c] = in[r * 4 + c] / len[r];
        }
        const float det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) + m[2] * (m[3] * m[7] - m[4] * m[6]);
        if (std::fabs(std::fabs(det) - 1.0f) > 0.1f) { ++rejected; return false; }
        const bool mirror = det < 0.0f;
        if (mirror)
            for (int c = 0; c < 3; ++c) m[6 + c] = -m[6 + c];
        float q[4];
        havenQFromM(m, q);
        auto angleBetween = [](const float a[4], const float b[4])
        {
            const float qInv[4] = {-b[0], -b[1], -b[2], b[3]};
            float d[4];
            havenQMul(a, qInv, d);
            return havenQAngleDeg(d);
        };
        const bool onSphere = sd < 0.05f;
        if (!T.measured)
        {
            // First call this frame that is the main view: on the camera sphere, or close to last frame's main rotation.
            const bool isMain = onSphere || (T.tracking && angleBetween(q, T.lastRaw) < 20.0f);
            if (isMain)
            {
                if (onSphere && !T.tracking) ++seeds;
                if (!T.tracking || frame - T.lastMeasured != 1u || angleBetween(q, T.lastRaw) > 25.0f)
                {
                    T.hist = T.phist = 0; // first frame, cut or very fast swing: no smoothing across it
                    ++restarts;
                }
                // Average two and three successive samples in series on High.
                // This cancels both 2- and 3-frame turn ripple. Max targets 2- and
                // 5-frame ripple. Group delay is 0.5 / 1.5 / 2.5 game frames.
                static constexpr float weights[3][6] = {
                    {0.5f, 0.5f},
                    {1.f/6, 2.f/6, 2.f/6, 1.f/6},
                    {0.1f, 0.2f, 0.2f, 0.2f, 0.2f, 0.1f}
                };
                const float *w = weights[level - 1];
                const int taps = 2 * level;
                for (int k = 5; k > 0; --k)
                    std::memcpy(T.hq[k], T.hist ? T.hq[k - 1] : q, sizeof(q));
                std::memcpy(T.hq[0], q, sizeof(q));
                T.hist = 1;
                float qs[4] = {0, 0, 0, 0};
                for (int k = 0; k < taps; ++k)
                {
                    const float sgn = (T.hq[k][0] * q[0] + T.hq[k][1] * q[1] + T.hq[k][2] * q[2] + T.hq[k][3] * q[3]) < 0.0f ? -1.0f : 1.0f;
                    for (int i = 0; i < 4; ++i) qs[i] += w[k] * sgn * T.hq[k][i];
                }
                havenQNorm(qs);
                std::memcpy(T.out, qs, sizeof(qs));
                // Position: same averaging, as an offset added to every call with this rotation (keeps their origins).
                {
                    const float pm[3] = {in[12], in[13], in[14]};
                    const float dx = pm[0] - T.hp[0][0], dy = pm[1] - T.hp[0][1], dz = pm[2] - T.hp[0][2];
                    if (dx*dx + dy*dy + dz*dz > 16.f) T.phist = 0;
                    for (int k = 5; k > 0; --k)
                        std::memcpy(T.hp[k], T.phist ? T.hp[k - 1] : pm, sizeof(pm));
                    std::memcpy(T.hp[0], pm, sizeof(pm));
                    T.phist = 1;
                    // Average local offsets to retain precision far from the origin.
                    for (int i = 0; i < 3; ++i)
                    {
                        float delta = 0.f;
                        for (int k = 1; k < taps; ++k) delta += w[k] * (T.hp[k][i] - pm[i]);
                        T.dpos[i] = delta;
                    }
                }
                std::memcpy(T.raw, q, sizeof(q));
                std::memcpy(T.lastRaw, q, sizeof(q));
                T.lastMeasured = frame;
                T.measured = true;
                T.tracking = true;
                ++frames;
            }
            else
                return false;
        }
        else if (onSphere && std::fabs(q[0] * T.raw[0] + q[1] * T.raw[1] + q[2] * T.raw[2] + q[3] * T.raw[3]) < 0.999999f)
        {
            // The real main view came later than the call that was taken for it: follow this one from next frame.
            std::memcpy(T.lastRaw, q, sizeof(q));
            return false;
        }
        // Same rotation as the main view this frame (also the copies with another origin): draw with the filtered one.
        if (std::fabs(q[0] * T.raw[0] + q[1] * T.raw[1] + q[2] * T.raw[2] + q[3] * T.raw[3]) < 0.999999f)
            return false;
        float mo[9], out[16];
        havenMFromQ(T.out, mo);
        std::memcpy(out, in, sizeof(out));
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) out[r * 4 + c] = mo[r * 3 + c] * len[r] * ((mirror && r == 2) ? -1.0f : 1.0f);
        out[12] += T.dpos[0];
        out[13] += T.dpos[1];
        out[14] += T.dpos[2];
        std::memcpy(saved, in, sizeof(in));
        std::memcpy(rdram + (camAddr & 0x03FFFFFFu), out, sizeof(out));
        ++applied;
        return true;
    }

    // 1a. Camera Far Clip Plane (zFar): NuCameraSetEx (0x114c90)
    //     Scales zFar (+0x4C) by farClipMultiplier while keeping zNear (+0x48) untouched.
    //     Restores caller's NUCAMERA::far after projection & frustum matrices are built so it never compounds.
    void havenCameraFarClipHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float mult = havenClampMult(havenGfxSettings().farClipMultiplier.load(std::memory_order_relaxed));
        const uint32_t camAddr = GPR_U32(ctx, 4);
        bool patched = false;
        float origFar = 0.0f;
        if (std::fabs(mult - 1.0f) > 0.001f && camAddr >= 0x10000u && camAddr < 0x03FFFF00u)
        {
            origFar = havenVdReadF32(rdram, camAddr + 0x4Cu);
            if (std::isfinite(origFar) && origFar > 0.1f && origFar < 1.0e7f)
            {
                const float newFar = std::clamp(origFar * mult, 1.0f, 1.0e7f);
                havenVdWriteF32(rdram, camAddr + 0x4Cu, newFar);
                patched = true;
            }
        }
        // Item #15: true widescreen / ultrawide - widen the horizontal FOV (and culling frustum).
        float origAspect = 0.0f;
        const bool aspectPatched = havenWsPatchCameraAspect(rdram, camAddr, origAspect);
        // PC smooth camera: draw from a filtered copy of NUCAMERA::mtx, put the game's own matrix back afterwards.
        float savedMtx[16];
        const bool mtxPatched = havenSmoothCamApply(rdram, camAddr, savedMtx);
        // haven-local: per-frame camera turn-step telemetry (only when PS2X_PERF_LOG=1) to verify raw turn smoothness.
        {
            static const bool stepLog = std::getenv("PS2X_PERF_LOG") != nullptr;
            if (stepLog && camAddr >= 0x10000u && camAddr < 0x03FFFF00u)
            {
                uint32_t frame = 0;
                std::memcpy(&frame, rdram + 0x6361ACu, 4);
                static uint32_t lastFrame = 0;
                if (frame != lastFrame)
                {
                    const float m12 = mtxPatched ? savedMtx[12] : havenVdReadF32(rdram, camAddr + 48u);
                    const float m13 = mtxPatched ? savedMtx[13] : havenVdReadF32(rdram, camAddr + 52u);
                    const float m14 = mtxPatched ? savedMtx[14] : havenVdReadF32(rdram, camAddr + 56u);
                    const float sx = havenVdReadF32(rdram, 0x527798u);
                    const float sy = havenVdReadF32(rdram, 0x52779Cu);
                    const float sz = havenVdReadF32(rdram, 0x5277A0u);
                    const float sd2 = (m12 - sx) * (m12 - sx) + (m13 - sy) * (m13 - sy) + (m14 - sz) * (m14 - sz);
                    if (sd2 < 0.01f)
                    {
                        const uint32_t dFrame = frame - lastFrame;
                        lastFrame = frame;
                        // Camera forward is row 2 (m[8], m[9], m[10])
                        const float fx = havenVdReadF32(rdram, camAddr + 32u);
                        const float fz = havenVdReadF32(rdram, camAddr + 40u);
                        const double yawDeg = std::atan2(static_cast<double>(fx), static_cast<double>(fz)) * (180.0 / 3.14159265358979323846);
                        int32_t stickX = 0, orbitYaw = 0;
                        int16_t lookYaw = 0;
                        std::memcpy(&stickX, rdram + 0x526EA4u, 4);
                        std::memcpy(&orbitYaw, rdram + 0x527798u + 0x2Cu, 4);
                        std::memcpy(&lookYaw, rdram + 0x527798u + 0x0Eu, 2);

                        static bool hasPrev = false;
                        const double rawYaw = mtxPatched ? std::atan2(double(savedMtx[8]), double(savedMtx[10])) * (180.0 / 3.14159265358979323846) : yawDeg;
                        static double prevRaw = 0.0, prevYaw = 0.0, histRaw[16] = {};
                        static int32_t prevOrbit = 0;
                        static int16_t prevLook = 0;
                        static double histDyaw[16] = {};
                        static int32_t histStick[16] = {}, histDorbit[16] = {}, histDlook[16] = {};
                        static uint32_t histDf[16] = {};
                        static int histN = 0;
                        static auto lastPrint = std::chrono::steady_clock::now();

                        if (hasPrev && dFrame == 1u)
                        {
                            double dy = yawDeg - prevYaw;
                            if (dy > 180.0) dy -= 360.0;
                            if (dy < -180.0) dy += 360.0;
                            const int32_t dOrbit = static_cast<int16_t>(orbitYaw - prevOrbit);
                            const int32_t dLook = static_cast<int16_t>(lookYaw - prevLook);
                            if (std::fabs(dy) > 0.05 && std::fabs(dy) < 12.0)
                            {
                                if (histN < 16)
                                {
                                    histRaw[histN] = std::remainder(rawYaw - prevRaw, 360.0);
                                    histDyaw[histN] = dy;
                                    histStick[histN] = stickX;
                                    histDorbit[histN] = dOrbit;
                                    histDlook[histN] = dLook;
                                    histDf[histN] = dFrame;
                                    ++histN;
                                }
                                if (histN == 16)
                                {
                                    const auto now = std::chrono::steady_clock::now();
                                    if (now - lastPrint >= std::chrono::seconds(2))
                                    {
                                        lastPrint = now;
                                        std::fprintf(stderr, "[haven-camstep] dyaw(deg):");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %.3f", histDyaw[i]);
                                        std::fprintf(stderr, " | raw:");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %.4f", histRaw[i]);
                                        std::fprintf(stderr, " | stick:");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %d", histStick[i]);
                                        std::fprintf(stderr, " | dOrbit:");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %d", histDorbit[i]);
                                        std::fprintf(stderr, " | dLook:");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %d", histDlook[i]);
                                        std::fprintf(stderr, " | df:");
                                        for (int i = 0; i < 16; ++i) std::fprintf(stderr, " %u", histDf[i]);
                                        std::fprintf(stderr, "\n");
                                    }
                                    histN = 0;
                                }
                            }
                            else
                            {
                                histN = 0;
                            }
                        }
                        else
                        {
                            histN = 0;
                        }
                        prevRaw = rawYaw;
                        prevYaw = yawDeg;
                        prevOrbit = orbitYaw;
                        prevLook = lookYaw;
                        hasPrev = true;
                    }
                }
            }
        }
        NuCameraSetEx_0x114c90(rdram, ctx, runtime);
        if (havenWsTraceOn())
            havenWsTraceCamera(rdram);
        if (mtxPatched)
            std::memcpy(rdram + (camAddr & 0x03FFFFFFu), savedMtx, sizeof(savedMtx));
        if (patched)
            havenVdWriteF32(rdram, camAddr + 0x4Cu, origFar);
        if (aspectPatched)
            havenVdWriteF32(rdram, camAddr + 0x44u, origAspect);
    }

    // 1b. Terrain patch camera near/far: NuFPatchUpdateCameraNearFar (0x16f388)
    //     $f12 = near (kept intact), $f13 = far (scaled by farClipMultiplier).
    void havenFPatchNearFarHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float mult = havenClampMult(havenGfxSettings().farClipMultiplier.load(std::memory_order_relaxed));
        if (std::fabs(mult - 1.0f) > 0.001f && std::isfinite(ctx->f[13]) && ctx->f[13] > 0.1f)
            ctx->f[13] = std::clamp(ctx->f[13] * mult, 1.0f, 1.0e7f);
        NuFPatchUpdateCameraNearFar_0x16f388(rdram, ctx, runtime);
    }

    // FrCubeGetVisiblePlates uses acos(planet radius / camera distance)
    // for its horizon. Scaling that radius collapses the horizon to the
    // 2048-unit minimum in orbit. Apply the user distance only to patch LOD.
    // 2b + 4a. Terrain patch fade/LOD stream distances: NuRndrFPatchSetFadeStream (0x170b40)
    //          $f12 = base LOD distance, $f13 = morph/fade fraction (multiplied by $f12 inside the function).
    //          Only scale $f12; scaling $f13 as well compounds by mult^2 and breaks vertex morphing.
    void havenFPatchFadeStreamHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto &s = havenGfxSettings();
        const float terrMult = havenClampMult(s.terrainChunkRadiusMultiplier.load(std::memory_order_relaxed));
        const float lodMult  = s.forceMaxLOD.load(std::memory_order_relaxed)
                                   ? 10.0f
                                   : havenClampMult(s.lodDistanceMultiplier.load(std::memory_order_relaxed));
        const float mult = std::max(terrMult, lodMult);
        if (std::fabs(mult - 1.0f) > 0.001f)
        {
            if (std::isfinite(ctx->f[12]) && ctx->f[12] > 0.0f)
                ctx->f[12] *= mult;
        }
        NuRndrFPatchSetFadeStream_0x170b40(rdram, ctx, runtime);
    }

    // 2c. Planet seen from space. The game draws at most the 92 nearest terrain plates, so from far away the rim popped in
    //     and out. Ask for up to 240; patch 50 (apply_runtime_patches.py) makes every table behind it hold 256, which leaves
    //     room for plates that are still on their way out.
    int g_havenPlateCap = 240;
    void havenVisiblePlatesHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (GPR_U32(ctx, 7) == 0x5Cu) // FrPlanetUpdatePlates and its background job 0x21e190
            SET_GPR_U32(ctx, 7, static_cast<uint32_t>(g_havenPlateCap));
        FrCubeGetVisiblePlates_0x226960(rdram, ctx, runtime);
    }


    // 3a. World trees / foliage / props draw fade distance: FrTreefade (0x2278b0)
    //     $f12 = fade distance; scaled by actorCullMultiplier (purely visual, decoupled from AI).
    void havenTreeFadeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float mult = havenClampMult(havenGfxSettings().actorCullMultiplier.load(std::memory_order_relaxed));
        if (std::fabs(mult - 1.0f) > 0.001f && std::isfinite(ctx->f[12]) && ctx->f[12] > 0.0f)
            ctx->f[12] *= mult;
        FrTreefade_0x2278b0(rdram, ctx, runtime);
    }

    // 3b. Actor & prop bounding-sphere visibility cull: NuCameraClipTestSphere (0x117120)
    //     Pure render visibility test (no AI involvement). Ensures actors/props/Runepots/vehicles
    //     are not culled prematurely when actorCullMultiplier > farClipMultiplier.
    void havenClipTestSphereHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto &s = havenGfxSettings();
        const float actorMult = havenClampMult(s.actorCullMultiplier.load(std::memory_order_relaxed));
        const float farMult   = havenClampMult(s.farClipMultiplier.load(std::memory_order_relaxed));
        bool patched = false;
        float origFar = 0.0f;
        if (actorMult > farMult + 0.001f)
        {
            origFar = havenVdReadF32(rdram, 0x37B28Cu);
            if (std::isfinite(origFar) && origFar > 0.1f && origFar < 1.0e7f)
            {
                const float ratio = actorMult / std::max(farMult, 0.5f);
                havenVdWriteF32(rdram, 0x37B28Cu, std::min(origFar * ratio, 1.0e7f));
                patched = true;
            }
        }
        NuCameraClipTestSphere_0x117120(rdram, ctx, runtime);
        if (patched)
            havenVdWriteF32(rdram, 0x37B28Cu, origFar);
    }

    // 4b. Scene colour cross-fade: NuGSceneProcessCrossFade (0x15cf18)
    //     Calls NuGobjApplyCrossFade -> NuGobjColourBlendGobj (scene/lighting vertex colour blending,
    //     NOT low-detail LOD degradation). Always allow it to run even when forceMaxLOD is enabled.
    void havenGSceneCrossFadeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        NuGSceneProcessCrossFade_0x15cf18(rdram, ctx, runtime);
    }

    // 4c. Character / enemy Time-Based Rendering (TBR) 2D impostor distance: TBRDrawCobs (0x1f59a0)
    //     TBRDrawCob (0x1f6498) multiplies each character's TBR switch distance (0x420($s1)) by the
    //     global scale at 0x4E0F30. Beyond that distance, characters/enemies render as pixelated 2D
    //     billboards from fbp=211. Scale 0x4E0F30 by up to 3.0x (capped so distant background crowds
    //     still use TBR and don't blow up VU1/GS to millions of tris/s), then restore 0x4E0F30.
    void havenTbrDrawCobsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto &s = havenGfxSettings();
        const float rawMult = s.forceMaxLOD.load(std::memory_order_relaxed)
                                  ? 3.0f
                                  : havenClampMult(s.lodDistanceMultiplier.load(std::memory_order_relaxed));
        const float mult = std::clamp(rawMult, 0.5f, 3.0f);
        bool patched = false;
        float origScale = 0.0f;
        if (std::fabs(mult - 1.0f) > 0.001f)
        {
            origScale = havenVdReadF32(rdram, 0x4E0F30u);
            if (std::isfinite(origScale) && origScale > 0.0f && origScale < 1.0e5f)
            {
                havenVdWriteF32(rdram, 0x4E0F30u, std::min(origScale * mult, 1.0e6f));
                patched = true;
            }
        }
        TBRDrawCobs_0x1f59a0(rdram, ctx, runtime);
        if (patched)
            havenVdWriteF32(rdram, 0x4E0F30u, origScale);
    }

    // 5. Level Fog Distance script command: executeRW_Fog_Dist (0x272ac0)
    //    Scales the level fog distance stored at 0x598338 by fogDistanceMultiplier (or disables if disableFog).
    void havenFogDistHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        executeRW_Fog_Dist_0x272ac0(rdram, ctx, runtime);
        const auto &s = havenGfxSettings();
        const bool noFog = (s.disableFog.load(std::memory_order_relaxed) != 0);
        const float mult = noFog ? 100.0f : havenClampMult(s.fogDistanceMultiplier.load(std::memory_order_relaxed));
        if (std::fabs(mult - 1.0f) > 0.001f)
        {
            const float cur = havenVdReadF32(rdram, 0x598338u);
            if (std::isfinite(cur) && cur > 0.0f)
                havenVdWriteF32(rdram, 0x598338u, std::min(cur * mult, 1.0e7f));
        }
    }

    // haven-local: planet terrain trace (missing mountains on the planet / sky-island levels).
    // Counts per second how often the planet terrain code runs and prints the planet fade / alpha values,
    // so a log shows where the terrain stops: no FrPlanetRndrOT, no NuRndrFPatchHeightField, or a fade of 0.
    // Prints only while a planet level is running. PS2X_PLANET_TRACE=0 turns it off.
    struct HavenPlanetTrace
    {
        uint32_t rndrOT = 0, backCull = 0, backCullNonZero = 0, updPlates = 0, enablePlate = 0, hfDraw = 0,
                 fpatchBegin = 0, rndrBkg = 0, rndrSea = 0, setFade = 0;
        uint32_t plateUpdate = 0, plateCreate = 0, plateLoadPatch = 0, plateRender = 0, plateRenderMesh = 0,
                 plateFind = 0, plateFindHit = 0, pvsCalls = 0, lastPvsCount = 0, initBG = 0;
        float lastSetFade[4] = {};
        std::chrono::steady_clock::time_point last{};
        int lines = 0;
    };
    inline HavenPlanetTrace &havenPlanetTrace()
    {
        static HavenPlanetTrace t;
        return t;
    }
    inline bool havenPlanetTraceOn()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_PLANET_TRACE");
            return !(v && v[0] == '0');
        }();
        return on;
    }
    inline void havenPlanetTraceMaybePrint(uint8_t *rdram)
    {
        auto &t = havenPlanetTrace();
        const auto now = std::chrono::steady_clock::now();
        if (t.last.time_since_epoch().count() == 0)
        {
            t.last = now;
            return;
        }
        const double secs = std::chrono::duration<double>(now - t.last).count();
        if (secs < 2.0)
            return;
        t.last = now;
        if (t.lines++ > 400)
            return;
        std::fprintf(stderr,
                     "[haven-planet] per s: RndrOT %.0f BackFaceCull %.0f (nonzero %.0f) UpdatePlates %.0f EnablePlate %.0f "
                     "FPatchBegin %.0f HeightField(draw) %.0f Bkg %.0f Sea %.0f | wldFade %.3f next %.3f sky %.3f atmos %.3f space %.3f "
                     "| SetFade x%u (%.1f %.1f %.1f %.1f)\n",
                     t.rndrOT / secs, t.backCull / secs, t.backCullNonZero / secs, t.updPlates / secs, t.enablePlate / secs,
                     t.fpatchBegin / secs, t.hfDraw / secs, t.rndrBkg / secs, t.rndrSea / secs,
                     havenVdReadF32(rdram, 0x50015Cu), havenVdReadF32(rdram, 0x500160u), havenVdReadF32(rdram, 0x500168u),
                     havenVdReadF32(rdram, 0x50016Cu), havenVdReadF32(rdram, 0x500170u),
                     t.setFade, t.lastSetFade[0], t.lastSetFade[1], t.lastSetFade[2], t.lastSetFade[3]);
        {
            // plate PVS table: 0x600 words at 0x5008F8, bit 31 = hidden by the level's PVS
            uint32_t hidden = 0, nonzero = 0;
            for (uint32_t i = 0; i < 0x600u; ++i)
            {
                uint32_t w = 0;
                std::memcpy(&w, rdram + 0x5008F8u + i * 4u, 4);
                hidden += (w >> 31) & 1u;
                nonzero += (w & 0x7FFFFFFFu) != 0u;
            }
            std::fprintf(stderr,
                         "[haven-planet] plates per s: Update %.0f Find %.0f (found %.0f) Create %.0f LoadPatchData %.0f "
                         "RenderMeshOT %.0f Render %.0f InitBG %u | PVS calls %u (last count %u), table: %u hidden, %u with data\n",
                         t.plateUpdate / secs, t.plateFind / secs, t.plateFindHit / secs, t.plateCreate / secs,
                         t.plateLoadPatch / secs, t.plateRenderMesh / secs, t.plateRender / secs, t.initBG, t.pvsCalls,
                         t.lastPvsCount, hidden, nonzero);
        }
        t.rndrOT = t.backCull = t.backCullNonZero = t.updPlates = t.enablePlate = t.hfDraw = t.fpatchBegin = t.rndrBkg =
            t.rndrSea = t.setFade = 0;
        t.plateUpdate = t.plateCreate = t.plateLoadPatch = t.plateRender = t.plateRenderMesh = t.plateFind = t.plateFindHit =
            t.pvsCalls = t.initBG = 0;
    }
    void havenPlanetRndrOTHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().rndrOT;
        FrPlanetRndrOT_0x21c940(rdram, ctx, runtime);
        havenPlanetTraceMaybePrint(rdram);
    }
    void havenPlanetBackFaceCullHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &t = havenPlanetTrace();
        ++t.backCull;
        FrPlanetBackFaceCull_0x21d8b0(rdram, ctx, runtime);
        if (GPR_U32(ctx, 2) != 0u)
            ++t.backCullNonZero;
    }
    void havenPlanetUpdatePlatesHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().updPlates;
        FrPlanetUpdatePlates_0x21bba8(rdram, ctx, runtime);
    }
    void havenPlanetEnablePlateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().enablePlate;
        FrPlanetEnablePlate_0x21e0a8(rdram, ctx, runtime);
    }
    void havenPlanetHeightFieldHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().hfDraw;
        NuRndrFPatchHeightField_0x170fd8(rdram, ctx, runtime);
    }
    void havenPlanetFPatchBeginHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().fpatchBegin;
        NuRndrFPatchBegin_0x16f798(rdram, ctx, runtime);
    }
    void havenPlanetRndrBkgHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().rndrBkg;
        FrPlanetRndrBkg_0x21e080(rdram, ctx, runtime);
    }
    void havenPlanetRndrSeaHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().rndrSea;
        FrPlanetRndrSea_0x21c6f0(rdram, ctx, runtime);
    }
    void havenPlanetSetFadeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &t = havenPlanetTrace();
        ++t.setFade;
        t.lastSetFade[0] = ctx->f[12];
        t.lastSetFade[1] = ctx->f[13];
        t.lastSetFade[2] = ctx->f[14];
        t.lastSetFade[3] = ctx->f[15];
        NuRndrFPatchSetFade_0x176b00(rdram, ctx, runtime);
    }
    void havenPlateUpdateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().plateUpdate;
        FrPlateUpdate_0x21e708(rdram, ctx, runtime);
    }
    void havenPlateFindHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &t = havenPlanetTrace();
        ++t.plateFind;
        FrPlateFind_0x2208c8(rdram, ctx, runtime);
        if (GPR_U32(ctx, 2) != 0u)
            ++t.plateFindHit;
    }
    void havenPlateCreateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().plateCreate;
        FrPlateCreate_0x21eac0(rdram, ctx, runtime);
    }
    void havenPlateLoadPatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().plateLoadPatch;
        std::fprintf(stderr, "[haven-planet]   FrPlateLoadPatchData(a0 0x%x a1 0x%x) ...\n", GPR_U32(ctx, 4), GPR_U32(ctx, 5));
        FrPlateLoadPatchData_0x21e370(rdram, ctx, runtime);
        std::fprintf(stderr, "[haven-planet]   FrPlateLoadPatchData done -> v0 0x%x\n", GPR_U32(ctx, 2));
    }
    void havenPlateRenderMeshHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().plateRenderMesh;
        // FrPlateRenderMeshOT returns at once unless *(0x5008C0) != 0, a0 >= 4 and (a1 & 2); then it walks the
        // *(0x5022F8) plates listed at 0x5020F8. Log the inputs whenever they change.
        static uint64_t lastKey = ~0ull;
        static int logs = 0;
        uint32_t w8c0 = 0, nPlates = 0;
        std::memcpy(&w8c0, rdram + 0x5008C0u, 4);
        std::memcpy(&nPlates, rdram + 0x5022F8u, 4);
        const uint32_t a0 = GPR_U32(ctx, 4), a1 = GPR_U32(ctx, 5);
        const uint64_t key = (uint64_t(a0) << 40) ^ (uint64_t(a1) << 20) ^ (uint64_t(w8c0 != 0) << 1) ^ nPlates;
        if (key != lastKey && logs < 60)
        {
            ++logs;
            lastKey = key;
            std::fprintf(stderr, "[haven-planet] FrPlateRenderMeshOT(a0 %d, a1 0x%x) *0x5008C0=0x%x plates %u%s\n", (int)a0, a1,
                         w8c0, nPlates, (w8c0 == 0u || (int)a0 < 4 || !(a1 & 2u)) ? "  -> returns at once" : "");
        }
        // Every 10 s: the per-plate fields the plate loop tests (id at +8 vs *0x500888 / *0x500890, flags at +0x14,
        // data pointer at +0x15C, fade at +0x16C - a plate with fade <= 0 is skipped).
        static std::chrono::steady_clock::time_point lastDump{};
        const auto now = std::chrono::steady_clock::now();
        if (nPlates && nPlates < 64u && std::chrono::duration<double>(now - lastDump).count() > 10.0 && logs < 200)
        {
            lastDump = now;
            ++logs;
            auto rd32 = [&](uint32_t addr) { uint32_t v = 0; std::memcpy(&v, rdram + (addr & 0x01FFFFFFu), 4); return v; };
            std::fprintf(stderr, "[haven-planet] plate list: %u plates, *0x500888=%d *0x500890=%d\n", nPlates,
                         (int)rd32(0x500888u), (int)rd32(0x500890u));
            for (uint32_t i = 0; i < nPlates; ++i)
            {
                const uint32_t pl = rd32(0x5020F8u + i * 4u);
                if (!pl || pl >= 0x2000000u)
                {
                    std::fprintf(stderr, "[haven-planet]   plate %u: ptr 0x%x\n", i, pl);
                    continue;
                }
                const uint32_t data = rd32(pl + 0x15Cu);
                float fade = 0.0f;
                const uint32_t fb = rd32(pl + 0x16Cu);
                std::memcpy(&fade, &fb, 4);
                std::fprintf(stderr, "[haven-planet]   plate %u: ptr 0x%x id %u flags 0x%x data 0x%x (*data 0x%x) fade %g\n", i, pl,
                             rd32(pl + 8u) & 0xFFFFu, rd32(pl + 0x14u), data,
                             (data && data < 0x2000000u) ? rd32(data) : 0u, fade);
            }
        }
        FrPlateRenderMeshOT_0x21f320(rdram, ctx, runtime);
    }
    void havenPlateRenderHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().plateRender;
        FrPlateRender_0x21ecd0(rdram, ctx, runtime);
    }
    void havenPlateApplyPvsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        auto &t = havenPlanetTrace();
        ++t.pvsCalls;
        t.lastPvsCount = GPR_U32(ctx, 5);
        std::fprintf(stderr, "[haven-planet] FrPlateApplyPVS(list 0x%x, count %d)\n", GPR_U32(ctx, 4), (int)GPR_U32(ctx, 5));
        FrPlateApplyPVS_0x220940(rdram, ctx, runtime);
    }
    void havenRenderInitBGHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++havenPlanetTrace().initBG;
        uint32_t w0 = 0, w1 = 0, wm = 0;
        std::memcpy(&w0, rdram + 0x654724u, 4);
        std::memcpy(&w1, rdram + 0x654728u, 4);
        std::memcpy(&wm, rdram + 0x4FDE44u, 4);
        std::fprintf(stderr, "[haven-planet] RWRenderInitBG start (planet 0x%x / 0x%x, load mesh flag %u, ctx %p)\n", w0, w1, wm, (void *)ctx);
        RWRenderInitBG_0x215930(rdram, ctx, runtime);
        std::fprintf(stderr, "[haven-planet] RWRenderInitBG returned (pc 0x%x)\n", ctx->pc);
    }
    // Each step of RWRenderInitBG, logged on entry and exit, to find the one that never finishes.
#define HAVEN_PLANET_STEP(NAME, FN)                                                                            \
    void havenPlanetStep_##NAME(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                         \
    {                                                                                                          \
        static int n = 0;                                                                                      \
        const bool log = n++ < 40;                                                                             \
        if (log)                                                                                               \
            std::fprintf(stderr, "[haven-planet]   %s(a0 0x%x a1 0x%x a2 0x%x) ...\n", #NAME, GPR_U32(ctx, 4),  \
                         GPR_U32(ctx, 5), GPR_U32(ctx, 6));                                                    \
        FN(rdram, ctx, runtime);                                                                               \
        if (log)                                                                                               \
            std::fprintf(stderr, "[haven-planet]   %s done -> v0 0x%x\n", #NAME, GPR_U32(ctx, 2));               \
    }
    HAVEN_PLANET_STEP(FrPlanetInit, FrPlanetInit_0x21dbd8)
    HAVEN_PLANET_STEP(FrTreeInit, FrTreeInit_0x227e20)
    HAVEN_PLANET_STEP(FrSurfaceInit, FrSurfaceInit_0x221038)
    HAVEN_PLANET_STEP(FrSurfaceOpenFiles, FrSurfaceOpenFiles_0x221de8)
    HAVEN_PLANET_STEP(FrPlanetLoadMeshData, FrPlanetLoadMeshData_0x21b430)
    HAVEN_PLANET_STEP(FrSurfaceLoadNoise, FrSurfaceLoadNoise_0x222008)
    HAVEN_PLANET_STEP(CutSceneServiceLoad, instNuGCutSceneServiceLoad_0x1d5d20)
#undef HAVEN_PLANET_STEP
    // rw_render_flags (0x4FDEF4): 0x2 planet, 0x4 planet mesh, 0x8 far, 0x10 plates, 0x20 tiles, 0x200 planet low-res
    // mesh. The level script switches them with lcopProcRWSet*Render. Log every switch with the caller.
#define HAVEN_RW_FLAG_SETTER(NAME, FN)                                                                         \
    void havenRwSet_##NAME(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)                             \
    {                                                                                                          \
        static int n = 0;                                                                                      \
        uint32_t before = 0, after = 0;                                                                        \
        std::memcpy(&before, rdram + 0x4FDEF4u, 4);                                                            \
        const uint32_t arg = GPR_U32(ctx, 4), ra = GPR_U32(ctx, 31);                                           \
        FN(rdram, ctx, runtime);                                                                               \
        std::memcpy(&after, rdram + 0x4FDEF4u, 4);                                                             \
        if (before != after && n++ < 200)                                                                      \
            std::fprintf(stderr, "[haven-planet] %s(%d) from 0x%x: render flags 0x%x -> 0x%x\n", #NAME, (int)arg, ra, \
                         before, after);                                                                       \
    }
    HAVEN_RW_FLAG_SETTER(RWSetPlanetRender, RWSetPlanetRender_0x217738)
    HAVEN_RW_FLAG_SETTER(RWSetPlanetMeshRender, RWSetPlanetMeshRender_0x217768)
    HAVEN_RW_FLAG_SETTER(RWSetPlanetLowResMeshRender, RWSetPlanetLowResMeshRender_0x217798)
    HAVEN_RW_FLAG_SETTER(RWSetFarRender, RWSetFarRender_0x2176f8)
    HAVEN_RW_FLAG_SETTER(RWSetPlateRender, RWSetPlateRender_0x2176a0)
    HAVEN_RW_FLAG_SETTER(RWSetTileRender, RWSetTileRender_0x217648)
#undef HAVEN_RW_FLAG_SETTER
    // PS2X_FORCE_PLANET_RENDER=1: keep the planet (0x2) and planet low-res mesh (0x200) render flags on (test only).
    void havenRwRenderHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool force = [] {
            const char *v = std::getenv("PS2X_FORCE_PLANET_RENDER");
            return v && v[0] == '1';
        }();
        if (force)
        {
            uint32_t f = 0;
            std::memcpy(&f, rdram + 0x4FDEF4u, 4);
            f |= 0x202u;
            std::memcpy(rdram + 0x4FDEF4u, &f, 4);
        }
        RWRender_0x2166a0(rdram, ctx, runtime);
    }
    // Planet lighting: FrPlanetSetLightColors(a0 -> 2 x vec4 at 0x5007E8, a1 -> 2 x vec4 at 0x6550D8) from ProcSunlight,
    // FrPlanetSetLightDir(a0) from RWRender. Logged every 2 s (the terrain in the rail level comes out far too dark).
    inline void havenLogVec4s(const char *what, uint8_t *rdram, uint32_t addr, int n)
    {
        std::string line;
        char b[64];
        for (int i = 0; i < n * 4; ++i)
        {
            float f = 0.0f;
            std::memcpy(&f, rdram + ((addr + i * 4u) & 0x01FFFFFFu), 4);
            std::snprintf(b, sizeof(b), "%s%.3f", (i % 4 == 0) ? (i ? " | " : "") : " ", f);
            line += b;
        }
        std::fprintf(stderr, "[haven-planet] %s @0x%x: %s\n", what, addr, line.c_str());
    }
    inline bool havenLightLogDue(int slot)
    {
        static std::chrono::steady_clock::time_point last[4]{};
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - last[slot]).count() < 2.0)
            return false;
        last[slot] = now;
        return true;
    }
    void havenSetLightColorsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenLightLogDue(0))
        {
            havenLogVec4s("SetLightColors a0", rdram, GPR_U32(ctx, 4), 2);
            havenLogVec4s("SetLightColors a1", rdram, GPR_U32(ctx, 5), 2);
        }
        FrPlanetSetLightColors_0x21dfe0(rdram, ctx, runtime);
    }
    void havenSetLightDirHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenLightLogDue(1))
        {
            std::fprintf(stderr, "[haven-planet] SetLightDir a0 0x%x a1 0x%x f12 %.3f f13 %.3f f14 %.3f\n", GPR_U32(ctx, 4), GPR_U32(ctx, 5),
                         ctx->f[12], ctx->f[13], ctx->f[14]);
            if (GPR_U32(ctx, 4) > 0x100000u && GPR_U32(ctx, 4) < 0x2000000u)
                havenLogVec4s("SetLightDir *a0", rdram, GPR_U32(ctx, 4), 3);
        }
        FrPlanetSetLightDir_0x21dfa8(rdram, ctx, runtime);
    }
    void havenAmbientHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenLightLogDue(2))
        {
            std::fprintf(stderr, "[haven-planet] NuRndrStreamSetAmbientLight a0 0x%x\n", GPR_U32(ctx, 4));
            if (GPR_U32(ctx, 4) > 0x100000u && GPR_U32(ctx, 4) < 0x2000000u)
                havenLogVec4s("ambient *a0", rdram, GPR_U32(ctx, 4), 1);
        }
        NuRndrStreamSetAmbientLight_0x1147e0(rdram, ctx, runtime);
    }
    void havenDirLightsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenLightLogDue(3))
        {
            std::fprintf(stderr, "[haven-planet] NuRndrStreamSetDirectionalLights a0 0x%x\n", GPR_U32(ctx, 4));
            if (GPR_U32(ctx, 4) > 0x100000u && GPR_U32(ctx, 4) < 0x2000000u)
                havenLogVec4s("dirlights *a0", rdram, GPR_U32(ctx, 4), 6);
        }
        NuRndrStreamSetDirectionalLights_0x1147d8(rdram, ctx, runtime);
    }
    inline void havenInstallPlanetTrace(PS2Runtime &runtime)
    {
        if (!havenPlanetTraceOn())
            return;
        const bool ok = runtime.registerFunction(0x21c940u, havenPlanetRndrOTHook) &
                        runtime.registerFunction(0x21d8b0u, havenPlanetBackFaceCullHook) &
                        runtime.registerFunction(0x21bba8u, havenPlanetUpdatePlatesHook) &
                        runtime.registerFunction(0x21e0a8u, havenPlanetEnablePlateHook) &
                        runtime.registerFunction(0x170fd8u, havenPlanetHeightFieldHook) &
                        runtime.registerFunction(0x16f798u, havenPlanetFPatchBeginHook) &
                        runtime.registerFunction(0x21e080u, havenPlanetRndrBkgHook) &
                        runtime.registerFunction(0x21c6f0u, havenPlanetRndrSeaHook) &
                        runtime.registerFunction(0x176b00u, havenPlanetSetFadeHook) &
                        runtime.registerFunction(0x21e708u, havenPlateUpdateHook) &
                        runtime.registerFunction(0x2208c8u, havenPlateFindHook) &
                        runtime.registerFunction(0x21eac0u, havenPlateCreateHook) &
                        runtime.registerFunction(0x21e370u, havenPlateLoadPatchHook) &
                        runtime.registerFunction(0x21f320u, havenPlateRenderMeshHook) &
                        runtime.registerFunction(0x21ecd0u, havenPlateRenderHook) &
                        runtime.registerFunction(0x220940u, havenPlateApplyPvsHook) &
                        runtime.registerFunction(0x215930u, havenRenderInitBGHook) &
                        runtime.registerFunction(0x21dbd8u, havenPlanetStep_FrPlanetInit) &
                        runtime.registerFunction(0x227e20u, havenPlanetStep_FrTreeInit) &
                        runtime.registerFunction(0x221038u, havenPlanetStep_FrSurfaceInit) &
                        runtime.registerFunction(0x221de8u, havenPlanetStep_FrSurfaceOpenFiles) &
                        runtime.registerFunction(0x21b430u, havenPlanetStep_FrPlanetLoadMeshData) &
                        runtime.registerFunction(0x222008u, havenPlanetStep_FrSurfaceLoadNoise) &
                        runtime.registerFunction(0x1d5d20u, havenPlanetStep_CutSceneServiceLoad) &
                        runtime.registerFunction(0x217738u, havenRwSet_RWSetPlanetRender) &
                        runtime.registerFunction(0x217768u, havenRwSet_RWSetPlanetMeshRender) &
                        runtime.registerFunction(0x217798u, havenRwSet_RWSetPlanetLowResMeshRender) &
                        runtime.registerFunction(0x2176f8u, havenRwSet_RWSetFarRender) &
                        runtime.registerFunction(0x2176a0u, havenRwSet_RWSetPlateRender) &
                        runtime.registerFunction(0x217648u, havenRwSet_RWSetTileRender) &
                        runtime.registerFunction(0x2166a0u, havenRwRenderHook) &
                        runtime.registerFunction(0x21dfe0u, havenSetLightColorsHook) &
                        runtime.registerFunction(0x21dfa8u, havenSetLightDirHook) &
                        runtime.registerFunction(0x1147e0u, havenAmbientHook) &
                        runtime.registerFunction(0x1147d8u, havenDirLightsHook);
        std::fprintf(stderr, "[haven-planet] terrain trace hooks: %s (PS2X_PLANET_TRACE=0 turns them off)\n", ok ? "ok" : "SOME FAILED");
    }

    // NewCamera clamps the orbit step per axis. A square speed envelope
    // makes full-stick turns surge four times per revolution. Use a circle
    // at the old diagonal maximum during unobstructed manual turns only.
    void havenOrbitClampHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31);
        if ((ra == 0x2A6748u || ra == 0x2A6768u) && ctx->f[12] == 0.2f && havenSmoothCamLevel())
        {
            int32_t stick = 0;
            std::memcpy(&stick, rdram + 0x526EA4u, 4);
            const uint32_t p = GPR_U32(ctx, 4) & 0x03FFFFFFu;
            if ((stick > 16 || stick < -16) && p >= 0x10000u && p <= 0x01FFFFF4u)
            {
                const float limit = ctx->f[12] * 1.41421356f;
                if (ra == 0x2A6748u)
                {
                    const float x = havenVdReadF32(rdram, p), z = havenVdReadF32(rdram, p + 8u);
                    const float d2 = x*x + z*z;
                    if (std::isfinite(d2) && d2 > limit*limit)
                    {
                        const float k = limit / std::sqrt(d2);
                        havenVdWriteF32(rdram, p, x*k);
                        havenVdWriteF32(rdram, p + 8u, z*k);
                    }
                }
                ctx->f[12] = limit;
            }
        }
        ClampF_0x2d4da8(rdram, ctx, runtime);
    }

    // haven-local: on-foot camera trace (camera gets caught / clips into props, levdoom 2026-12-10). Read-only.
    // NewCamera (0x2a4d08) moves a colliding sphere at 0x527798 towards its wanted spot. Blocked by something, its top
    // speed (0x5279C8) falls from 0.20 to 0.05 per frame and grows back by 0.01; at 0.06 or less the wanted distance is
    // pulled in to 0.4; after 30 blocked frames (+0x3A) the collision call is skipped, so it goes through things.
    // Prints up to 4 lines per second while one of those is happening. PS2X_CAMERA_TRACE=0 turns it off.
    static bool havenTraceOrbit = false;
    void havenCameraTraceHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // Only scale horizontal orbit input during NewCamera. Keep the game's
        // dead zone and restore the pad value for other consumers.
        int32_t stick = 0, dead = 0;
        std::memcpy(&stick, rdram + 0x526EA4u, 4);
        std::memcpy(&dead, rdram + 0x51ECB8u, 4);
        const int havenTurnPercent = havenGfxSettings().cameraSpeedPct.load(std::memory_order_relaxed);
        const bool scale = havenTurnPercent < 100 && stick >= -128 && stick <= 128 &&
                           dead >= 0 && dead < 128 && std::abs(stick) > dead;
        if (scale)
        {
            const int range = 128 - dead;
            const int peak = std::max(dead + 1, (128 * havenTurnPercent + 50) / 100);
            const int32_t magnitude = dead + ((std::abs(stick) - dead) * (peak - dead) + range / 2) / range;
            const int32_t adjusted = stick < 0 ? -magnitude : magnitude;
            std::memcpy(rdram + 0x526EA4u, &adjusted, 4);
        }
        NewCamera_0x2a4d08(rdram, ctx, runtime);
        if (scale) std::memcpy(rdram + 0x526EA4u, &stick, 4);
        if (!havenTraceOrbit) return;
        static uint32_t frames = 0, hits = 0, slow = 0, pulledIn = 0, through = 0, sinceLine = 0, lines = 0;
        auto i16 = [&](uint32_t a) { int16_t v; std::memcpy(&v, rdram + a, 2); return static_cast<int>(v); };
        auto i32 = [&](uint32_t a) { int32_t v; std::memcpy(&v, rdram + a, 4); return static_cast<int>(v); };
        auto f32 = [&](uint32_t a) { return havenVdReadF32(rdram, a); };
        constexpr uint32_t kCam = 0x527798u, kPlayer = 0x526CC0u;
        const int stuck = i16(kCam + 0x3Au);
        const float speed = f32(0x5279C8u);
        const bool noCollide = stuck >= 30;
        const bool hit = !noCollide && i32(0x39C5B8u) != 0; // set by this frame's NewTerrain call only
        ++frames;
        hits += hit;
        slow += speed < 0.1f;
        pulledIn += speed <= 0.06f;
        through += noCollide;
        ++sinceLine;
        if (sinceLine < 15u || lines >= 4000u || !(hit || noCollide || speed < 0.1f))
            return;
        sinceLine = 0;
        ++lines;
        std::fprintf(stderr,
                     "[haven-cam] frames %u: blocked %u slow %u pulled-in %u no-collision %u | cam (%.2f %.2f %.2f) wants (%.2f %.2f %.2f) "
                     "dist %.2f speed %.3f stuck %d | haven (%.2f %.2f %.2f) | hit normal (%.2f %.2f %.2f) platform %d rays %d\n",
                     frames, hits, slow, pulledIn, through, f32(kCam), f32(kCam + 4u), f32(kCam + 8u), f32(kCam + 0x14u),
                     f32(kCam + 0x18u), f32(kCam + 0x1Cu), f32(kCam + 0x28u), speed, stuck, f32(kPlayer + 0x98u),
                     f32(kPlayer + 0x9Cu), f32(kPlayer + 0xA0u), f32(0x39C598u), f32(0x39C59Cu), f32(0x39C5A0u),
                     i32(0x39C8D4u), i32(0x52795Cu));
        frames = hits = slow = pulledIn = through = 0;
    }
    inline void havenInstallCameraTrace(PS2Runtime &runtime)
    {
        const char *v = std::getenv("PS2X_CAMERA_TRACE");
        const char *perf = std::getenv("PS2X_PERF_LOG");
        havenTraceOrbit = v ? v[0] != '0' : perf && perf[0] == '1';
        const bool ok = runtime.registerFunction(0x2a4d08u, havenCameraTraceHook);
        std::fprintf(stderr, "[haven-cam] horizontal turn input %d%%\n", havenGfxSettings().cameraSpeedPct.load());
        std::fprintf(stderr, "[haven-cam] on-foot camera trace: %s (PS2X_CAMERA_TRACE=0 turns it off)\n", ok ? "ok" : "FAILED");
    }

    // haven-local: exact 16-bit trig for camera rotation (eliminates per-frame camera turn judder).
    // Haven's PS2 NuAtan2D (0x10ca20) uses a 512-entry uninterpolated octant table (10..20 angle-unit steps,
    // 0.056..0.112 deg = 2..4 px at 1080p), and FastRotateXY / NuMtxRotateX / NuMtxRotateY shift 16-bit angles
    // right by 1 (sra 1) before table lookup. Together they quantize smooth camera turns into alternating
    // uneven step sizes per frame (e.g. 4, 5, 4, 4, 5) even at a locked 60 FPS.
    void havenExactAtan2DHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const float y = ctx->f[12];
        const float x = ctx->f[13];
        if (!std::isfinite(y) || !std::isfinite(x))
        {
            NuAtan2D_0x10ca20(rdram, ctx, runtime);
            return;
        }
        int32_t res = 0;
        if (y == 0.0f)
            res = (x < 0.0f) ? 0x8000 : 0;
        else if (x == 0.0f)
            res = (y < 0.0f) ? 0xC000 : 0x4000;
        else
        {
            constexpr double kRadToNu = 65536.0 / (2.0 * 3.14159265358979323846);
            const int32_t ang = static_cast<int32_t>(std::lround(std::atan2(static_cast<double>(y), static_cast<double>(x)) * kRadToNu));
            res = (y < 0.0f && x > 0.0f) ? ang : static_cast<int32_t>(static_cast<uint32_t>(ang) & 0xFFFFu);
        }
        SET_GPR_S32(ctx, 2, res);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactFastRotateXYHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t outAddr = GPR_U32(ctx, 6);
        if (outAddr < 0x1000u || outAddr >= 0x03FFFFF0u)
        {
            FastRotateXY_0x2d49d0(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double ry = static_cast<double>(GPR_U32(ctx, 4) & 0xFFFFu) * kNuToRad;
        const double rx = static_cast<double>(GPR_U32(ctx, 5) & 0xFFFFu) * kNuToRad;
        const double dist = static_cast<double>(ctx->f[12]);
        const double r = std::sin(rx) * dist;
        havenVdWriteF32(rdram, outAddr + 0u, static_cast<float>(std::sin(ry) * r));
        havenVdWriteF32(rdram, outAddr + 4u, static_cast<float>(std::cos(rx) * dist));
        havenVdWriteF32(rdram, outAddr + 8u, static_cast<float>(std::cos(ry) * r));
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactMtxRotateXHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mtxAddr = GPR_U32(ctx, 4);
        if (mtxAddr < 0x1000u || mtxAddr >= 0x03FFFFC0u)
        {
            NuMtxRotateX_0x10b760(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double rad = static_cast<double>(GPR_U32(ctx, 5) & 0xFFFFu) * kNuToRad;
        const float c = static_cast<float>(std::cos(rad));
        const float s = static_cast<float>(std::sin(rad));
        for (uint32_t row = 0; row < 4u; ++row)
        {
            const uint32_t base = mtxAddr + row * 16u;
            const float y = havenVdReadF32(rdram, base + 4u);
            const float z = havenVdReadF32(rdram, base + 8u);
            havenVdWriteF32(rdram, base + 4u, y * c - z * s);
            havenVdWriteF32(rdram, base + 8u, y * s + z * c);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactMtxRotateYHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mtxAddr = GPR_U32(ctx, 4);
        if (mtxAddr < 0x1000u || mtxAddr >= 0x03FFFFC0u)
        {
            NuMtxRotateY_0x10b8e8(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double rad = static_cast<double>(GPR_U32(ctx, 5) & 0xFFFFu) * kNuToRad;
        const float c = static_cast<float>(std::cos(rad));
        const float s = static_cast<float>(std::sin(rad));
        for (uint32_t row = 0; row < 4u; ++row)
        {
            const uint32_t base = mtxAddr + row * 16u;
            const float x = havenVdReadF32(rdram, base + 0u);
            const float z = havenVdReadF32(rdram, base + 8u);
            havenVdWriteF32(rdram, base + 0u, x * c + z * s);
            havenVdWriteF32(rdram, base + 8u, z * c - x * s);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactMtxRotateZHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mtxAddr = GPR_U32(ctx, 4);
        if (mtxAddr < 0x1000u || mtxAddr >= 0x03FFFFC0u)
        {
            NuMtxRotateZ_0x10ba70(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double rad = static_cast<double>(GPR_U32(ctx, 5) & 0xFFFFu) * kNuToRad;
        const float c = static_cast<float>(std::cos(rad));
        const float s = static_cast<float>(std::sin(rad));
        for (uint32_t row = 0; row < 4u; ++row)
        {
            const uint32_t base = mtxAddr + row * 16u;
            const float x = havenVdReadF32(rdram, base + 0u);
            const float y = havenVdReadF32(rdram, base + 4u);
            havenVdWriteF32(rdram, base + 0u, x * c - y * s);
            havenVdWriteF32(rdram, base + 4u, x * s + y * c);
        }
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactMtxSetRotationZHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t mtxAddr = GPR_U32(ctx, 4);
        if (mtxAddr < 0x1000u || mtxAddr >= 0x03FFFFC0u)
        {
            NuMtxSetRotationZ_0x10b2d0(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double rad = static_cast<double>(GPR_U32(ctx, 5) & 0xFFFFu) * kNuToRad;
        const float c = static_cast<float>(std::cos(rad));
        const float s = static_cast<float>(std::sin(rad));
        const float m[16] = {
             c,  s, 0.0f, 0.0f,
            -s,  c, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f
        };
        std::memcpy(rdram + (mtxAddr & 0x03FFFFFFu), m, sizeof(m));
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenExactFastRotateXHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t outAddr = GPR_U32(ctx, 5);
        if (outAddr < 0x1000u || outAddr >= 0x03FFFFF0u)
        {
            FastRotateX_0x2d4988(rdram, ctx, runtime);
            return;
        }
        constexpr double kNuToRad = (2.0 * 3.14159265358979323846) / 65536.0;
        const double rad = static_cast<double>(GPR_U32(ctx, 4) & 0xFFFFu) * kNuToRad;
        const double dist = static_cast<double>(ctx->f[12]);
        havenVdWriteF32(rdram, outAddr + 0u, static_cast<float>(std::sin(rad) * dist));
        havenVdWriteF32(rdram, outAddr + 8u, static_cast<float>(std::cos(rad) * dist));
        ctx->pc = GPR_U32(ctx, 31);
    }

    inline void havenInstallViewDistanceHooks(PS2Runtime &runtime)
    {
        const bool ok1 = runtime.registerFunction(0x114c90u, havenCameraFarClipHook);
        const bool ok2 = runtime.registerFunction(0x16f388u, havenFPatchNearFarHook);
        runtime.registerFunction(0x226960u, havenVisiblePlatesHook);
        const bool ok4 = runtime.registerFunction(0x170b40u, havenFPatchFadeStreamHook);
        const bool ok5 = runtime.registerFunction(0x2278b0u, havenTreeFadeHook);
        const bool ok6 = runtime.registerFunction(0x117120u, havenClipTestSphereHook);
        const bool ok7 = runtime.registerFunction(0x15cf18u, havenGSceneCrossFadeHook);
        const bool ok8 = runtime.registerFunction(0x272ac0u, havenFogDistHook);
        const bool ok9 = runtime.registerFunction(0x1f59a0u, havenTbrDrawCobsHook);
        const bool okTrig = runtime.registerFunction(0x10ca20u, havenExactAtan2DHook) &&
                            runtime.registerFunction(0x2d49d0u, havenExactFastRotateXYHook) &&
                            runtime.registerFunction(0x2d4988u, havenExactFastRotateXHook) &&
                            runtime.registerFunction(0x10b2d0u, havenExactMtxSetRotationZHook) &&
                            runtime.registerFunction(0x10b760u, havenExactMtxRotateXHook) &&
                            runtime.registerFunction(0x10b8e8u, havenExactMtxRotateYHook) &&
                            runtime.registerFunction(0x10ba70u, havenExactMtxRotateZHook);
        havenInstallWidescreenHooks(runtime); // Item #15
        havenInstallPlanetTrace(runtime); // haven-local: planet terrain trace
        runtime.registerFunction(0x2D4DA8u, havenOrbitClampHook);
        havenInstallExactSave(runtime); // haven-local: saves remember the exact spot
        havenInstallCameraTrace(runtime); // haven-local: on-foot camera trace
        std::fprintf(stderr, "[haven-view] draw/LOD/fog hooks: cam=%d fpatchNF=%d fade=%d tree=%d cull=%d lod=%d fog=%d tbr=%d trig=%d\n",
                     ok1, ok2, ok4, ok5, ok6, ok7, ok8, ok9, okTrig ? 1 : 0);
    }
}
