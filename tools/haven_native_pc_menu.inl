// haven-local: Native in-game PC SETTINGS menu (Item #19, OpenGOAL-style).
// Built directly on Haven's own pause/options menu engine (PauseActiveSubMenu, DrawPauseMenu,
// GetGameString, NuFntPrintEx, DrawPanel, JonSFXVol) so it uses Haven's exact font, panel art,
// golden highlight, button icons, and sound effects â€” with zero ImGui overlay required.
#pragma once

#include "haven_gfx_settings.h"
#include "haven_native_pad.inl"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace
{
    // Scratch guest RDRAM region right after the DLL.DAT fixed homes (0x02000000..0x02126000).
    // Safe in our 64 MB guest RDRAM (game heap/stacks stay below 0x02000000).
    constexpr uint32_t kPcGameOptsTableAddr = 0x02126000u; // 4-row Game Options table
    constexpr uint32_t kPcDisplayTableAddr  = 0x02126100u; // 8-row PC SETTINGS table
    constexpr uint32_t kPcQualityTableAddr  = 0x02126200u; // 6-row QUALITY SETTINGS table
    constexpr uint32_t kPcViewFogTableAddr  = 0x02126300u; // 8-row VIEW & FOG table
    constexpr uint32_t kPcControlsTableAddr = 0x02126400u; // 8-row CONTROLS table
    constexpr uint32_t kPcCameraTableAddr   = 0x02126480u; // 7-row CAMERA OPTIONS table (ends 0x021264C0)
    constexpr uint32_t kPcHdrTableAddr      = 0x021264C0u; // 6-row HDR table (ends 0x021264F8)
    constexpr uint32_t kPcRebind1TableAddr  = 0x02126500u; // 8-row REBIND KEYS (actions)
    constexpr uint32_t kPcRebind2TableAddr  = 0x02126600u; // 8-row MORE KEYS (triggers/sys)
    constexpr uint32_t kPcRebind3TableAddr  = 0x02126700u; // 6-row MOVE KEYS (WASD)
    constexpr uint32_t kPcMainMenuTableAddr = 0x02126780u; // 6-row Main Menu (+ QUIT TO DESKTOP)
    constexpr uint32_t kPcStringPoolAddr    = 0x02126800u; // 96 x 64-byte dynamic strings (0x7F00..0x7F5F)
    constexpr uint32_t kPcPromptRingAddr    = 0x02128000u; // 16 x 1024-byte translated prompt ring
    // Reuse existing code-region no-op stub PauseInactiveOpt (0x2e11e8) as our single
    // menu-row callback dispatcher (registerFunction requires an existing code-region address).
    constexpr uint32_t kPcMenuDispatchAddr  = 0x002e11e8u;

    // Custom Haven text IDs intercepted in GetGameString (0x2735E8)
    constexpr uint32_t kTidPcSettingsTitle  = 0x7F00u;
    constexpr uint32_t kTidPcQualityTitle   = 0x7F02u;
    constexpr uint32_t kTidPcViewFogTitle   = 0x7F03u;
    constexpr uint32_t kTidPcControlsTitle  = 0x7F04u;
    constexpr uint32_t kTidPcRebind1Title   = 0x7F05u;
    constexpr uint32_t kTidPcRebind2Title   = 0x7F06u;
    constexpr uint32_t kTidPcRebind3Title   = 0x7F07u;
    constexpr uint32_t kTidPcCameraTitle    = 0x7F08u;
    constexpr uint32_t kTidRowDisplayMode   = 0x7F10u;
    constexpr uint32_t kTidRowResolution    = 0x7F11u;
    constexpr uint32_t kTidRowRenderScale   = 0x7F12u;
    constexpr uint32_t kTidRowAspectRatio   = 0x7F13u;
    constexpr uint32_t kTidRowFilter        = 0x7F14u;
    constexpr uint32_t kTidRowMsaa          = 0x7F15u;
    constexpr uint32_t kTidRowAniso         = 0x7F16u;
    constexpr uint32_t kTidRowFpsCounter    = 0x7F17u;
    constexpr uint32_t kTidRowResetDefaults = 0x7F18u;
    constexpr uint32_t kTidRowFarClip       = 0x7F19u;
    constexpr uint32_t kTidRowTerrainRad    = 0x7F1Au;
    constexpr uint32_t kTidRowActorCull     = 0x7F1Bu;
    constexpr uint32_t kTidRowLodDist       = 0x7F1Cu;
    constexpr uint32_t kTidRowForceMaxLod   = 0x7F1Du;
    constexpr uint32_t kTidRowFogDist       = 0x7F1Eu;
    constexpr uint32_t kTidRowDisableFog    = 0x7F1Fu;
    // Controls settings (0x7F20..0x7F27)
    constexpr uint32_t kTidRowPromptStyle   = 0x7F20u;
    constexpr uint32_t kTidRowMouseLook     = 0x7F21u;
    constexpr uint32_t kTidRowMouseSens     = 0x7F22u;
    constexpr uint32_t kTidRowInvertMouseY  = 0x7F23u;
    constexpr uint32_t kTidRowDeadzone      = 0x7F24u;
    constexpr uint32_t kTidRowRumble        = 0x7F25u;
    constexpr uint32_t kTidRowResetKeys     = 0x7F26u;
    constexpr uint32_t kTidRowQuitDesktop   = 0x7F27u;
    // Camera inversion settings (0x7F28..0x7F2B)
    constexpr uint32_t kTidRowCamOnFoot     = 0x7F28u;
    constexpr uint32_t kTidRowCamVehicle    = 0x7F29u;
    constexpr uint32_t kTidRowCamFlight     = 0x7F2Au;
    constexpr uint32_t kTidRowCamAimRail    = 0x7F2Bu;
    constexpr uint32_t kTidRowFrameGen      = 0x7F2Cu;
    constexpr uint32_t kTidRowRayTracing    = 0x7F2Du;
    constexpr uint32_t kTidRowSmoothCam     = 0x7F2Eu; // haven-local: PC smooth camera
    constexpr uint32_t kTidRowCameraSpeed   = 0x7F2Fu;
    // Keybind rows (0x7F30 + HavenPadAction 0..19)
    constexpr uint32_t kTidRowBindBase      = 0x7F30u;

    // HDR page (0x7F50..0x7F55; the string pool holds 0x7F00..0x7F5F)
    constexpr uint32_t kTidPcHdrTitle       = 0x7F50u;
    constexpr uint32_t kTidRowHdrMode       = 0x7F51u;
    constexpr uint32_t kTidRowHdrHighlights = 0x7F52u;
    constexpr uint32_t kTidRowHdrPaper      = 0x7F53u;
    constexpr uint32_t kTidRowHdrPeak       = 0x7F54u;
    constexpr uint32_t kTidRowHdrColours    = 0x7F55u;

    inline uint32_t havenMenuRead32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0;
        std::memcpy(&v, rdram + (addr & 0x03FFFFFFu), 4);
        return v;
    }

    inline void havenMenuWrite32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & 0x03FFFFFFu), &v, 4);
    }

    inline void havenMenuInitTables(uint8_t *rdram)
    {
        // 1. Game Options table (5 rows + null terminator):
        //    Vibration, Centre Screen, CAMERA OPTIONS, PC SETTINGS, Exit
        const uint32_t gameOpts[] = {
            0x00000044u, 0x002e1890u, // Vibration -> fnPauseSwapRummble
            0x0000000au, 0x002e1730u, // Centre Screen -> fnPauseCentre (original)
            kTidPcCameraTitle,   kPcMenuDispatchAddr, // CAMERA OPTIONS -> per-mode camera invert
            kTidPcSettingsTitle, kPcMenuDispatchAddr, // PC SETTINGS -> native menu
            0x00000010u, 0x002e1178u, // Exit -> PauseDeactivateSubMenuAccSfx
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(gameOpts) / sizeof(gameOpts[0]); ++i)
            havenMenuWrite32(rdram, kPcGameOptsTableAddr + static_cast<uint32_t>(i * 4u), gameOpts[i]);

        // 2. PC SETTINGS table (9 rows + null terminator)
        const uint32_t pcDisplay[] = {
            kTidRowDisplayMode,  kPcMenuDispatchAddr,
            kTidRowResolution,   kPcMenuDispatchAddr,
            kTidRowRenderScale,  kPcMenuDispatchAddr,
            kTidRowAspectRatio,  kPcMenuDispatchAddr,
            kTidPcQualityTitle,  kPcMenuDispatchAddr,
            kTidPcViewFogTitle,  kPcMenuDispatchAddr,
            kTidPcControlsTitle, kPcMenuDispatchAddr,
            kTidPcHdrTitle,      kPcMenuDispatchAddr,
            0x00000010u,         0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcDisplay) / sizeof(pcDisplay[0]); ++i)
            havenMenuWrite32(rdram, kPcDisplayTableAddr + static_cast<uint32_t>(i * 4u), pcDisplay[i]);

        // 3. QUALITY SETTINGS table (7 rows + null terminator)
        const uint32_t pcQuality[] = {
            kTidRowFilter,        kPcMenuDispatchAddr,
            kTidRowMsaa,          kPcMenuDispatchAddr,
            kTidRowAniso,         kPcMenuDispatchAddr,
            kTidRowFrameGen,      kPcMenuDispatchAddr,
            kTidRowRayTracing,    kPcMenuDispatchAddr,
            kTidRowFpsCounter,    kPcMenuDispatchAddr,
            kTidRowResetDefaults, kPcMenuDispatchAddr,
            0x00000010u,          0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcQuality) / sizeof(pcQuality[0]); ++i)
            havenMenuWrite32(rdram, kPcQualityTableAddr + static_cast<uint32_t>(i * 4u), pcQuality[i]);

        // 4. VIEW & FOG table (8 rows + null terminator)
        const uint32_t pcViewFog[] = {
            kTidRowFarClip,     kPcMenuDispatchAddr,
            kTidRowTerrainRad,  kPcMenuDispatchAddr,
            kTidRowActorCull,   kPcMenuDispatchAddr,
            kTidRowLodDist,     kPcMenuDispatchAddr,
            kTidRowForceMaxLod, kPcMenuDispatchAddr,
            kTidRowFogDist,     kPcMenuDispatchAddr,
            kTidRowDisableFog,  kPcMenuDispatchAddr,
            0x00000010u,        0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcViewFog) / sizeof(pcViewFog[0]); ++i)
            havenMenuWrite32(rdram, kPcViewFogTableAddr + static_cast<uint32_t>(i * 4u), pcViewFog[i]);

        // 5. CONTROLS table (8 rows + null terminator)
        const uint32_t pcControls[] = {
            kTidRowPromptStyle,  kPcMenuDispatchAddr,
            kTidRowMouseLook,    kPcMenuDispatchAddr,
            kTidRowMouseSens,    kPcMenuDispatchAddr,
            kTidRowInvertMouseY, kPcMenuDispatchAddr,
            kTidRowDeadzone,     kPcMenuDispatchAddr,
            kTidRowRumble,       kPcMenuDispatchAddr,
            kTidPcRebind1Title,  kPcMenuDispatchAddr,
            0x00000010u,         0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcControls) / sizeof(pcControls[0]); ++i)
            havenMenuWrite32(rdram, kPcControlsTableAddr + static_cast<uint32_t>(i * 4u), pcControls[i]);

        // 5b. CAMERA OPTIONS table (7 rows + null terminator)
        const uint32_t pcCamera[] = {
            kTidRowCamOnFoot,  kPcMenuDispatchAddr,
            kTidRowCamVehicle, kPcMenuDispatchAddr,
            kTidRowCamFlight,  kPcMenuDispatchAddr,
            kTidRowCamAimRail, kPcMenuDispatchAddr,
            kTidRowSmoothCam,  kPcMenuDispatchAddr,
            kTidRowCameraSpeed,kPcMenuDispatchAddr,
            0x00000010u,       0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcCamera) / sizeof(pcCamera[0]); ++i)
            havenMenuWrite32(rdram, kPcCameraTableAddr + static_cast<uint32_t>(i * 4u), pcCamera[i]);

        // 5c. HDR table (6 rows + null terminator)
        const uint32_t pcHdr[] = {
            kTidRowHdrMode,       kPcMenuDispatchAddr,
            kTidRowHdrHighlights, kPcMenuDispatchAddr,
            kTidRowHdrPaper,      kPcMenuDispatchAddr,
            kTidRowHdrPeak,       kPcMenuDispatchAddr,
            kTidRowHdrColours,    kPcMenuDispatchAddr,
            0x00000010u,          0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcHdr) / sizeof(pcHdr[0]); ++i)
            havenMenuWrite32(rdram, kPcHdrTableAddr + static_cast<uint32_t>(i * 4u), pcHdr[i]);

        // 6. REBIND KEYS page 1 (8 rows: face buttons + L1/R1 + MORE KEYS + Exit)
        const uint32_t pcRebind1[] = {
            kTidRowBindBase + HAVEN_ACT_CROSS,    kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_CIRCLE,   kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_SQUARE,   kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_TRIANGLE, kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_L1,       kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_R1,       kPcMenuDispatchAddr,
            kTidPcRebind2Title,                   kPcMenuDispatchAddr,
            0x00000010u,                          0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcRebind1) / sizeof(pcRebind1[0]); ++i)
            havenMenuWrite32(rdram, kPcRebind1TableAddr + static_cast<uint32_t>(i * 4u), pcRebind1[i]);

        // 7. MORE KEYS page 2 (8 rows: L2/R2/L3/R3/Start/Select + MOVE KEYS + Exit)
        const uint32_t pcRebind2[] = {
            kTidRowBindBase + HAVEN_ACT_L2,     kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_R2,     kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_L3,     kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_R3,     kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_START,  kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_SELECT, kPcMenuDispatchAddr,
            kTidPcRebind3Title,                 kPcMenuDispatchAddr,
            0x00000010u,                        0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcRebind2) / sizeof(pcRebind2[0]); ++i)
            havenMenuWrite32(rdram, kPcRebind2TableAddr + static_cast<uint32_t>(i * 4u), pcRebind2[i]);

        // 8. MOVE KEYS page 3 (6 rows: WASD + Reset Keys + Exit)
        const uint32_t pcRebind3[] = {
            kTidRowBindBase + HAVEN_ACT_MOVE_UP,    kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_MOVE_DOWN,  kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_MOVE_LEFT,  kPcMenuDispatchAddr,
            kTidRowBindBase + HAVEN_ACT_MOVE_RIGHT, kPcMenuDispatchAddr,
            kTidRowResetKeys,                       kPcMenuDispatchAddr,
            0x00000010u,                            0x002e1178u, // Exit
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcRebind3) / sizeof(pcRebind3[0]); ++i)
            havenMenuWrite32(rdram, kPcRebind3TableAddr + static_cast<uint32_t>(i * 4u), pcRebind3[i]);

        // 9. Extended Main Menu table (0x5889A0 + QUIT TO DESKTOP)
        const uint32_t pcMainMenu[] = {
            0x0000001Cu, 0x002dba00u, // New Game -> fnPauseSelectAutosave
            0x00000066u, 0x002e14b0u, // Load Game -> fnPauseMCLoadGameNoWarning
            0x00000014u, 0x002e18f8u, // Game Options -> fnPauseGameOptions
            0x00000016u, 0x002e1b30u, // Sound Options -> fnPauseSfxOptions
            0x00000370u, 0x002e1ea0u, // Extras -> fnPauseExtras
            kTidRowQuitDesktop, kPcMenuDispatchAddr, // QUIT TO DESKTOP
            0u, 0u
        };
        for (size_t i = 0; i < sizeof(pcMainMenu) / sizeof(pcMainMenu[0]); ++i)
            havenMenuWrite32(rdram, kPcMainMenuTableAddr + static_cast<uint32_t>(i * 4u), pcMainMenu[i]);
    }

    // Play a Haven UI sound effect safely (JonSFXVol(sfxId, 0, 1.0f) at 0x2D3540).
    inline void havenPlayMenuSfx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t sfxId)
    {
        const R5900Context saved = *ctx;
        SET_GPR_U32(ctx, 4, sfxId);
        SET_GPR_U32(ctx, 5, 0u);
        const uint32_t oneBits = 0x3F800000u;
        std::memcpy(&ctx->f[12], &oneBits, 4);
        SET_GPR_U32(ctx, 31, 0u);
        ctx->pc = 0x2D3540u;
        JonSFXVol_0x2d3540(rdram, ctx, runtime);
        *ctx = saved;
    }

    inline bool havenCyclePcSetting(uint32_t tableAddr, uint32_t selRow, int delta)
    {
        auto &s = havenGfxSettings();
        static const int kScaleVals[] = {50, 75, 100, 125, 150, 200};
        static const int kMsaaVals[]  = {1, 2, 4, 8};
        static const int kAnisoVals[] = {1, 2, 4, 8, 16};

        const int maxMsaa = s.maxMsaaSupported.load(std::memory_order_relaxed);
        int msaaCount = 1;
        for (int i = 1; i < 4; ++i) if (kMsaaVals[i] <= maxMsaa) msaaCount = i + 1;

        const int maxAniso = s.maxAnisoSupported.load(std::memory_order_relaxed);
        int anisoCount = 1;
        for (int i = 1; i < 5; ++i) if (kAnisoVals[i] <= maxAniso) anisoCount = i + 1;

        if (tableAddr == kPcDisplayTableAddr)
        {
            if (selRow == 0u)
            {
                s.displayMode.store((s.displayMode.load() + delta + 3) % 3);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 1u)
            {
                havenApplyResPreset((s.resPreset.load() + delta + 5) % 5);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 2u)
            {
                int cur = s.renderScalePct.load(), idx = 2;
                for (int i = 0; i < 6; ++i) if (kScaleVals[i] == cur) idx = i;
                idx = (idx + delta + 6) % 6;
                s.renderScalePct.store(kScaleVals[idx]);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 3u)
            {
                s.aspectMode.store((s.aspectMode.load() + delta + kHavenAspectModes) % kHavenAspectModes);
                havenSaveGfxSettings();
                return true;
            }
        }
        else if (tableAddr == kPcQualityTableAddr)
        {
            if (selRow == 0u)
            {
                s.presentFilter.store(s.presentFilter.load() ? 0 : 1);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 1u)
            {
                int cur = s.msaaSamples.load(), idx = 0;
                for (int i = 0; i < msaaCount; ++i) if (kMsaaVals[i] == cur) idx = i;
                idx = (idx + delta + msaaCount) % msaaCount;
                s.msaaSamples.store(kMsaaVals[idx]);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 2u)
            {
                int cur = s.anisoLevel.load(), idx = 0;
                for (int i = 0; i < anisoCount; ++i) if (kAnisoVals[i] == cur) idx = i;
                idx = (idx + delta + anisoCount) % anisoCount;
                s.anisoLevel.store(kAnisoVals[idx]);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 3u)
            {
                const int d = (delta == 0) ? 1 : delta;
                s.frameGenMode.store((s.frameGenMode.load() + d + 5) % 5);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 4u)
            {
                const int d = (delta == 0) ? 1 : delta;
                s.rayTracingMode.store((s.rayTracingMode.load() + d + 3) % 3);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 5u)
            {
                s.showFps.store(s.showFps.load() ? 0 : 1);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 6u && delta == 0)
            {
                s.displayMode.store(0);
                havenApplyResPreset(0);
                s.renderScalePct.store(100);
                s.aspectMode.store(0);
                s.presentFilter.store(1);
                s.msaaSamples.store(1);
                s.anisoLevel.store(1);
                s.frameGenMode.store(0);
                s.rayTracingMode.store(0);
                s.showFps.store(0);
                s.hdrMode.store(0);
                s.hdrHighlights.store(1);
                s.hdrPaperWhite.store(0);
                s.hdrPeak.store(0);
                s.hdrVivid.store(0);
                s.farClipMultiplier.store(1.0f);
                s.terrainChunkRadiusMultiplier.store(1.0f);
                s.actorCullMultiplier.store(1.0f);
                s.lodDistanceMultiplier.store(1.0f);
                s.fogDistanceMultiplier.store(1.0f);
                s.forceMaxLOD.store(0);
                s.disableFog.store(0);
                havenSaveGfxSettings();
                return true;
            }
        }
        else if (tableAddr == kPcHdrTableAddr)
        {
            static const int kPaper[] = {0, 100, 150, 200, 250, 300, 400}; // nits, 0 = auto
            static const int kPeak[]  = {0, 400, 600, 800, 1000, 1500, 2000};
            const auto step = [&](std::atomic<int> &target, const int (&vals)[7])
            {
                int idx = 0;
                for (int i = 0; i < 7; ++i)
                    if (vals[i] == target.load()) idx = i;
                target.store(vals[(idx + delta + 7) % 7]);
            };
            if (selRow == 0u) s.hdrMode.store(s.hdrMode.load() ? 0 : 1);
            else if (selRow == 1u) s.hdrHighlights.store((s.hdrHighlights.load() + delta + 3) % 3);
            else if (selRow == 2u) step(s.hdrPaperWhite, kPaper);
            else if (selRow == 3u) step(s.hdrPeak, kPeak);
            else if (selRow == 4u) s.hdrVivid.store(s.hdrVivid.load() ? 0 : 1);
            else return false;
            havenSaveGfxSettings();
            return true;
        }
        else if (tableAddr == kPcViewFogTableAddr)
        {
            static const float kMultSteps[] = {0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 5.0f, 8.0f, 10.0f};
            auto stepMult = [&](std::atomic<float> &target)
            {
                const float cur = target.load();
                int idx = 1;
                for (int i = 0; i < 8; ++i)
                    if (std::fabs(kMultSteps[i] - cur) < 0.1f) { idx = i; break; }
                idx = (idx + delta + 8) % 8;
                target.store(kMultSteps[idx]);
                havenSaveGfxSettings();
            };
            if (selRow == 0u) { stepMult(s.farClipMultiplier); return true; }
            if (selRow == 1u) { stepMult(s.terrainChunkRadiusMultiplier); return true; }
            if (selRow == 2u) { stepMult(s.actorCullMultiplier); return true; }
            if (selRow == 3u) { stepMult(s.lodDistanceMultiplier); return true; }
            if (selRow == 4u) { s.forceMaxLOD.store(s.forceMaxLOD.load() ? 0 : 1); havenSaveGfxSettings(); return true; }
            if (selRow == 5u) { stepMult(s.fogDistanceMultiplier); return true; }
            if (selRow == 6u) { s.disableFog.store(s.disableFog.load() ? 0 : 1); havenSaveGfxSettings(); return true; }
        }
        else if (tableAddr == kPcControlsTableAddr)
        {
            if (selRow == 0u)
            {
                s.promptStyle.store((s.promptStyle.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 1u)
            {
                s.mouseLookMode.store((s.mouseLookMode.load() + delta + 3) % 3);
                s.mouseCaptured.store(0);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 2u)
            {
                static const float kSens[] = {0.25f, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
                const float cur = s.mouseSensitivity.load();
                int idx = 3;
                float best = 999.0f;
                for (int i = 0; i < 8; ++i)
                {
                    const float d = std::fabs(kSens[i] - cur);
                    if (d < best) { best = d; idx = i; }
                }
                s.mouseSensitivity.store(kSens[(idx + delta + 8) % 8]);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 3u)
            {
                s.invertMouseY.store(s.invertMouseY.load() ? 0 : 1);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 4u)
            {
                static const int kDz[] = {5, 10, 15, 20, 25, 30, 35};
                const int cur = s.stickDeadzonePct.load();
                int idx = 2;
                for (int i = 0; i < 7; ++i) if (kDz[i] == cur) idx = i;
                s.stickDeadzonePct.store(kDz[(idx + delta + 7) % 7]);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 5u)
            {
                const int next = s.rumbleEnabled.load() ? 0 : 1;
                s.rumbleEnabled.store(next);
                if (!next) haven_pad::stopAllRumble();
                havenSaveGfxSettings();
                return true;
            }
        }
        if (tableAddr == kPcCameraTableAddr)
        {
            if (selRow == 0u)
            {
                s.camInvertOnFoot.store((s.camInvertOnFoot.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 1u)
            {
                s.camInvertVehicle.store((s.camInvertVehicle.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 2u)
            {
                s.camInvertFlight.store((s.camInvertFlight.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 3u)
            {
                s.camInvertAimRail.store((s.camInvertAimRail.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 5u)
            {
                const int old = s.cameraSpeedPct.load();
                const int next = std::clamp(old + delta, 35, 100);
                if (old == next) return false;
                s.cameraSpeedPct.store(next);
                havenSaveGfxSettings();
                return true;
            }
            if (selRow == 4u)
            {
                s.smoothCamera.store((s.smoothCamera.load() + delta + 4) % 4);
                havenSaveGfxSettings();
                return true;
            }
        }
        return false;
    }

    inline void havenPushNativeSubmenu(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                       uint32_t tableAddr, uint32_t titleTextId)
    {
        havenMenuInitTables(rdram);
        const uint32_t retAddr = GPR_U32(ctx, 31);
        SET_GPR_U32(ctx, 4, tableAddr);
        SET_GPR_U32(ctx, 5, 1u); // standard Haven submenu list
        SET_GPR_U32(ctx, 31, 0u);
        ctx->pc = 0x2DA378u;
        PauseActiveSubMenu_0x2da378(rdram, ctx, runtime);
        const uint32_t depth = havenMenuRead32(rdram, 0x587F1Cu);
        if (depth < 6u)
            havenMenuWrite32(rdram, 0x587F40u + depth * 4u, titleTextId);
        SET_GPR_U32(ctx, 31, retAddr);
        ctx->pc = retAddr;
    }

    // Hook for fnPauseGameOptions (0x2e18f8): opens our 4-row Game Options table with "PC SETTINGS".
    void havenPauseGameOptionsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        havenPushNativeSubmenu(rdram, ctx, runtime, kPcGameOptsTableAddr, 0x2Au);
    }

    // Hook for PauseInactiveOpt (0x2e11e8): dispatches all our native PC SETTINGS rows cleanly.
    void havenPcMenuDispatchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t depth = havenMenuRead32(rdram, 0x587F1Cu);
        if (depth < 6u)
        {
            const uint32_t tableAddr = havenMenuRead32(rdram, 0x587F20u + depth * 4u);
            const uint32_t selRow    = havenMenuRead32(rdram, 0x737048u + depth * 4u);
            if (tableAddr == kPcMainMenuTableAddr && selRow == 5u)
            {
                const uint32_t retAddr = GPR_U32(ctx, 31);
                havenPlayMenuSfx(rdram, ctx, runtime, 0x11Bu);
                havenGfxSettings().quitRequested.store(1, std::memory_order_relaxed);
                ctx->pc = retAddr;
                return;
            }
            if (tableAddr == kPcGameOptsTableAddr && selRow == 2u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcCameraTableAddr, kTidPcCameraTitle);
                return;
            }
            if (tableAddr == kPcGameOptsTableAddr && selRow == 3u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcDisplayTableAddr, kTidPcSettingsTitle);
                return;
            }
            if (tableAddr == kPcDisplayTableAddr && selRow == 4u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcQualityTableAddr, kTidPcQualityTitle);
                return;
            }
            if (tableAddr == kPcDisplayTableAddr && selRow == 5u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcViewFogTableAddr, kTidPcViewFogTitle);
                return;
            }
            if (tableAddr == kPcDisplayTableAddr && selRow == 6u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcControlsTableAddr, kTidPcControlsTitle);
                return;
            }
            if (tableAddr == kPcDisplayTableAddr && selRow == 7u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcHdrTableAddr, kTidPcHdrTitle);
                return;
            }
            if (tableAddr == kPcControlsTableAddr && selRow == 6u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcRebind1TableAddr, kTidPcRebind1Title);
                return;
            }
            if (tableAddr == kPcRebind1TableAddr && selRow == 6u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcRebind2TableAddr, kTidPcRebind2Title);
                return;
            }
            if (tableAddr == kPcRebind2TableAddr && selRow == 6u)
            {
                havenPushNativeSubmenu(rdram, ctx, runtime, kPcRebind3TableAddr, kTidPcRebind3Title);
                return;
            }
            if (tableAddr == kPcRebind1TableAddr || tableAddr == kPcRebind2TableAddr || tableAddr == kPcRebind3TableAddr)
            {
                const uint32_t retAddr = GPR_U32(ctx, 31);
                if (tableAddr == kPcRebind3TableAddr && selRow == 4u)
                {
                    havenResetKeyBinds();
                    havenSaveGfxSettings();
                    havenPlayMenuSfx(rdram, ctx, runtime, 0x11Bu);
                }
                else
                {
                    int act = -1;
                    if (tableAddr == kPcRebind1TableAddr && selRow < 6u)
                    {
                        static const int kMap1[6] = {HAVEN_ACT_CROSS, HAVEN_ACT_CIRCLE, HAVEN_ACT_SQUARE, HAVEN_ACT_TRIANGLE, HAVEN_ACT_L1, HAVEN_ACT_R1};
                        act = kMap1[selRow];
                    }
                    else if (tableAddr == kPcRebind2TableAddr && selRow < 6u)
                    {
                        static const int kMap2[6] = {HAVEN_ACT_L2, HAVEN_ACT_R2, HAVEN_ACT_L3, HAVEN_ACT_R3, HAVEN_ACT_START, HAVEN_ACT_SELECT};
                        act = kMap2[selRow];
                    }
                    else if (tableAddr == kPcRebind3TableAddr && selRow < 4u)
                    {
                        static const int kMap3[4] = {HAVEN_ACT_MOVE_UP, HAVEN_ACT_MOVE_DOWN, HAVEN_ACT_MOVE_LEFT, HAVEN_ACT_MOVE_RIGHT};
                        act = kMap3[selRow];
                    }
                    if (act >= 0)
                    {
                        havenGfxSettings().rebindAction.store(act, std::memory_order_relaxed);
                        havenPlayMenuSfx(rdram, ctx, runtime, 0x11Bu);
                    }
                }
                ctx->pc = retAddr;
                return;
            }
            if (tableAddr == kPcDisplayTableAddr || tableAddr == kPcQualityTableAddr ||
                tableAddr == kPcViewFogTableAddr || tableAddr == kPcControlsTableAddr ||
                tableAddr == kPcCameraTableAddr || tableAddr == kPcHdrTableAddr)
            {
                const uint32_t retAddr = GPR_U32(ctx, 31);
                const int delta = (tableAddr == kPcQualityTableAddr && selRow == 6u) ? 0 : +1;
                if (havenCyclePcSetting(tableAddr, selRow, delta))
                    havenPlayMenuSfx(rdram, ctx, runtime, 0x11Bu);
                ctx->pc = retAddr;
                return;
            }
        }
        PauseInactiveOpt_0x2e11e8(rdram, ctx, runtime);
    }

    // Case-insensitive substring helper for dynamic button prompt translation.
    inline bool havenMatchCI(const char *s, const char *lit, size_t &lenOut)
    {
        size_t i = 0;
        while (lit[i] != '\0')
        {
            if (s[i] == '\0') return false;
            const char a = (s[i] >= 'A' && s[i] <= 'Z') ? static_cast<char>(s[i] + 32) : s[i];
            const char b = (lit[i] >= 'A' && lit[i] <= 'Z') ? static_cast<char>(lit[i] + 32) : lit[i];
            if (a != b) return false;
            ++i;
        }
        lenOut = i;
        return true;
    }

    // Translates PlayStation glyphs ('*' = Cross, '^' = Circle) and tutorial button names
    // into Xbox or live rebound Keyboard/Mouse prompts when promptStyle resolves to Xbox/Keyboard.
    inline uint32_t havenTranslateButtonPrompts(uint8_t *rdram, uint32_t guestStrAddr)
    {
        if (guestStrAddr == 0u || guestStrAddr >= 0x04000000u)
            return guestStrAddr;
        const int style = haven_pad::resolvedPromptStyle(); // 1=PS, 2=Xbox, 3=Keyboard
        if (style == 1)
            return guestStrAddr;

        const char *src = reinterpret_cast<const char *>(rdram + (guestStrAddr & 0x03FFFFFFu));
        bool hasToken = false;
        for (size_t i = 0; i < 1000 && src[i] != '\0'; ++i)
        {
            const char c = src[i];
            if (c == '*' || c == '^') { hasToken = true; break; }
            if (c == 'B' || c == 'b' || c == 'A' || c == 'a')
            {
                size_t dummy = 0;
                if (havenMatchCI(src + i, "button", dummy) || havenMatchCI(src + i, "analog stick", dummy))
                {
                    hasToken = true;
                    break;
                }
            }
        }
        if (!hasToken)
            return guestStrAddr;

        const auto &cfg = havenGfxSettings();
        auto kbTag = [&](int act, char *tmp, size_t n) -> const char * {
            std::snprintf(tmp, n, "[%s]", havenBindName(cfg.keyBinds[act].load(std::memory_order_relaxed)));
            return tmp;
        };

        char out[1024];
        size_t o = 0;
        auto append = [&](const char *t) {
            while (*t && o + 1 < sizeof(out)) out[o++] = *t++;
        };

        char tmp[32];
        size_t i = 0;
        while (src[i] != '\0' && o + 1 < sizeof(out))
        {
            if (src[i] == '*')
            {
                append(style == 2 ? "[A]" : kbTag(HAVEN_ACT_CROSS, tmp, sizeof(tmp)));
                ++i;
                continue;
            }
            if (src[i] == '^')
            {
                append(style == 2 ? "[B]" : kbTag(HAVEN_ACT_CIRCLE, tmp, sizeof(tmp)));
                ++i;
                continue;
            }
            size_t mlen = 0;
            if (havenMatchCI(src + i, "L1 button", mlen))
            {
                append(style == 2 ? "LB" : kbTag(HAVEN_ACT_L1, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "R1 button", mlen))
            {
                append(style == 2 ? "RB" : kbTag(HAVEN_ACT_R1, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "L2 button", mlen))
            {
                append(style == 2 ? "LT" : kbTag(HAVEN_ACT_L2, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "R2 button", mlen))
            {
                append(style == 2 ? "RT" : kbTag(HAVEN_ACT_R2, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "L3 button", mlen))
            {
                append(style == 2 ? "LS" : kbTag(HAVEN_ACT_L3, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "R3 button", mlen))
            {
                append(style == 2 ? "RS" : kbTag(HAVEN_ACT_R3, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "left analog stick", mlen))
            {
                append(style == 2 ? "Left Stick" : "WASD");
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "right analog stick", mlen))
            {
                append(style == 2 ? "Right Stick" : "Mouse");
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Cross button", mlen))
            {
                append(style == 2 ? "A button" : kbTag(HAVEN_ACT_CROSS, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Circle button", mlen))
            {
                append(style == 2 ? "B button" : kbTag(HAVEN_ACT_CIRCLE, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Square button", mlen))
            {
                append(style == 2 ? "X button" : kbTag(HAVEN_ACT_SQUARE, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Triangle button", mlen))
            {
                append(style == 2 ? "Y button" : kbTag(HAVEN_ACT_TRIANGLE, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Start button", mlen))
            {
                append(style == 2 ? "Menu button" : kbTag(HAVEN_ACT_START, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            if (havenMatchCI(src + i, "Select button", mlen))
            {
                append(style == 2 ? "View button" : kbTag(HAVEN_ACT_SELECT, tmp, sizeof(tmp)));
                i += mlen; continue;
            }
            out[o++] = src[i++];
        }
        out[o] = '\0';

        static uint32_t s_ringSlot = 0u;
        const uint32_t dstAddr = kPcPromptRingAddr + ((s_ringSlot++ & 15u) * 1024u);
        std::memcpy(rdram + (dstAddr & 0x03FFFFFFu), out, o + 1u);
        return dstAddr;
    }

    // Hook for GetGameString (0x2735E8): returns live formatted strings for our custom 0x7F00..0x7F5F IDs
    // and dynamically translates PlayStation button prompts to Xbox / Keyboard-Mouse prompts.
    void havenGetGameStringHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t tid = GPR_U32(ctx, 4);
        if (tid < 0x7F00u || tid > 0x7F5Fu)
        {
            GetGameString_0x2735e8(rdram, ctx, runtime);
            const uint32_t origPtr = GPR_U32(ctx, 2);
            const uint32_t newPtr = havenTranslateButtonPrompts(rdram, origPtr);
            if (newPtr != origPtr)
                SET_GPR_U32(ctx, 2, newPtr);
            return;
        }

        const auto &s = havenGfxSettings();
        char buf[64] = {};
        if (tid >= kTidRowBindBase && tid < kTidRowBindBase + static_cast<uint32_t>(HavenGfxSettings::kNumKeyBinds))
        {
            const int act = static_cast<int>(tid - kTidRowBindBase);
            static const char *const kActLbl[HavenGfxSettings::kNumKeyBinds] = {
                "JUMP / OK", "BACK / DODGE", "ATTACK", "SHIELD",
                "L1", "R1", "L2", "R2",
                "L3", "R3", "START", "SELECT",
                "MOVE UP", "MOVE DOWN", "MOVE LEFT", "MOVE RIGHT",
                "DPAD UP", "DPAD DOWN", "DPAD LEFT", "DPAD RIGHT"
            };
            const bool waiting = (s.rebindAction.load(std::memory_order_relaxed) == act);
            if (waiting)
                std::snprintf(buf, sizeof(buf), "%s: PRESS KEY...", kActLbl[act]);
            else
                std::snprintf(buf, sizeof(buf), "%s: %s", kActLbl[act], havenBindName(s.keyBinds[act].load()));
        }
        else switch (tid)
        {
        case kTidPcSettingsTitle:
            std::snprintf(buf, sizeof(buf), "PC SETTINGS");
            break;
        case kTidPcQualityTitle:
            std::snprintf(buf, sizeof(buf), "QUALITY SETTINGS");
            break;
        case kTidPcViewFogTitle:
            std::snprintf(buf, sizeof(buf), "VIEW AND FOG");
            break;
        case kTidPcControlsTitle:
            std::snprintf(buf, sizeof(buf), "CONTROLS");
            break;
        case kTidPcRebind1Title:
            std::snprintf(buf, sizeof(buf), "REBIND KEYS");
            break;
        case kTidPcRebind2Title:
            std::snprintf(buf, sizeof(buf), "MORE KEYS");
            break;
        case kTidPcRebind3Title:
            std::snprintf(buf, sizeof(buf), "MOVE KEYS");
            break;
        case kTidPcCameraTitle:
            std::snprintf(buf, sizeof(buf), "CAMERA OPTIONS");
            break;
        case kTidRowPromptStyle:
        {
            static const char *kLbl[] = {"AUTO", "PLAYSTATION", "XBOX", "KEYBOARD"};
            std::snprintf(buf, sizeof(buf), "PROMPTS: %s", kLbl[std::clamp(s.promptStyle.load(), 0, 3)]);
            break;
        }
        case kTidRowMouseLook:
        {
            static const char *kLbl[] = {"OFF", "HOLD RMB", "CAPTURE (F4)"};
            std::snprintf(buf, sizeof(buf), "MOUSE LOOK: %s", kLbl[std::clamp(s.mouseLookMode.load(), 0, 2)]);
            break;
        }
        case kTidRowMouseSens:
            std::snprintf(buf, sizeof(buf), "MOUSE SENS: %.2fX", s.mouseSensitivity.load());
            break;
        case kTidRowInvertMouseY:
            std::snprintf(buf, sizeof(buf), "INVERT MOUSE Y: %s", s.invertMouseY.load() ? "ON" : "OFF");
            break;
        case kTidRowDeadzone:
            std::snprintf(buf, sizeof(buf), "DEADZONE: %d%%", std::clamp(s.stickDeadzonePct.load(), 5, 35));
            break;
        case kTidRowRumble:
            std::snprintf(buf, sizeof(buf), "RUMBLE: %s", s.rumbleEnabled.load() ? "ON" : "OFF");
            break;
        case kTidRowResetKeys:
            std::snprintf(buf, sizeof(buf), "RESET KEYS");
            break;
        case kTidRowQuitDesktop:
            std::snprintf(buf, sizeof(buf), "QUIT TO DESKTOP");
            break;
        case kTidRowCamOnFoot:
        {
            static const char *kLbl[] = {"OFF", "INVERT X", "INVERT Y", "INVERT X+Y"};
            std::snprintf(buf, sizeof(buf), "ON-FOOT CAM: %s", kLbl[std::clamp(s.camInvertOnFoot.load(), 0, 3)]);
            break;
        }
        case kTidRowCamVehicle:
        {
            static const char *kLbl[] = {"OFF", "INVERT X", "INVERT Y", "INVERT X+Y"};
            std::snprintf(buf, sizeof(buf), "VEHICLE CAM: %s", kLbl[std::clamp(s.camInvertVehicle.load(), 0, 3)]);
            break;
        }
        case kTidRowCamFlight:
        {
            static const char *kLbl[] = {"OFF", "INVERT X", "INVERT Y", "INVERT X+Y"};
            std::snprintf(buf, sizeof(buf), "FLIGHT CAM: %s", kLbl[std::clamp(s.camInvertFlight.load(), 0, 3)]);
            break;
        }
        case kTidRowCamAimRail:
        {
            static const char *kLbl[] = {"OFF", "INVERT X", "INVERT Y", "INVERT X+Y"};
            std::snprintf(buf, sizeof(buf), "AIM / RAIL CAM: %s", kLbl[std::clamp(s.camInvertAimRail.load(), 0, 3)]);
            break;
        }
        case kTidRowCameraSpeed:
        {
            const int speed = std::clamp(s.cameraSpeedPct.load(), 35, 100);
            char bar[] = "----------";
            bar[((speed - 35) * 9 + 32) / 65] = 'O';
            std::snprintf(buf, sizeof(buf), "SPEED: %s %d%%", bar, speed);
            break;
        }
        case kTidRowSmoothCam:
        {
            static const char *kLbl[] = {"OFF", "LOW", "HIGH", "MAX"};
            std::snprintf(buf, sizeof(buf), "SMOOTH CAMERA: %s", kLbl[std::clamp(s.smoothCamera.load(), 0, 3)]);
            break;
        }
        case kTidRowDisplayMode:
        {
            static const char *kLbl[] = {"WINDOWED", "BORDERLESS", "FULLSCREEN"};
            std::snprintf(buf, sizeof(buf), "DISPLAY: %s", kLbl[std::clamp(s.displayMode.load(), 0, 2)]);
            break;
        }
        case kTidRowResolution:
        {
            static const char *kLbl[] = {"PS2 640X448", "720P", "1080P", "1440P", "4K"};
            std::snprintf(buf, sizeof(buf), "RESOLUTION: %s", kLbl[std::clamp(s.resPreset.load(), 0, 4)]);
            break;
        }
        case kTidRowRenderScale:
            std::snprintf(buf, sizeof(buf), "RENDER SCALE: %d%%", std::clamp(s.renderScalePct.load(), 50, 200));
            break;
        case kTidRowAspectRatio:
        {
            static const char *kLbl[] = {"4:3", "16:9", "16:10", "21:9", "32:9", "AUTO", "STRETCH"};
            std::snprintf(buf, sizeof(buf), "ASPECT RATIO: %s", kLbl[std::clamp(s.aspectMode.load(), 0, kHavenAspectModes - 1)]);
            break;
        }
        case kTidRowFilter:
            std::snprintf(buf, sizeof(buf), "FILTER: %s", s.presentFilter.load() ? "LINEAR" : "NEAREST");
            break;
        case kTidRowMsaa:
        {
            const int m = s.msaaSamples.load();
            if (m <= 1) std::snprintf(buf, sizeof(buf), "ANTI-ALIASING: OFF");
            else        std::snprintf(buf, sizeof(buf), "ANTI-ALIASING: %dX MSAA", m);
            break;
        }
        case kTidRowAniso:
        {
            const int a = s.anisoLevel.load();
            if (a <= 1) std::snprintf(buf, sizeof(buf), "ANISOTROPIC: OFF");
            else        std::snprintf(buf, sizeof(buf), "ANISOTROPIC: %dX", a);
            break;
        }
        case kTidRowFrameGen:
        {
            static const char *kFgLbl[] = {"OFF", "2X (120)", "3X (180)", "4X (240)", "AUTO"};
            std::snprintf(buf, sizeof(buf), "FRAME GEN: %s", kFgLbl[std::clamp(s.frameGenMode.load(), 0, 4)]);
            break;
        }
        case kTidRowRayTracing:
        {
            static const char *kRtLbl[] = {"OFF", "LOW", "HIGH"};
            std::snprintf(buf, sizeof(buf), "RAY TRACING: %s", kRtLbl[std::clamp(s.rayTracingMode.load(), 0, 2)]);
            break;
        }
        case kTidPcHdrTitle:
            std::snprintf(buf, sizeof(buf), "HDR");
            break;
        case kTidRowHdrMode:
            // ON but not live: Windows has HDR switched off (Win + Alt + B), or the screen has none.
            std::snprintf(buf, sizeof(buf), "HDR: %s", !s.hdrMode.load() ? "OFF" : s.hdrActive.load() ? "ON" : "WAITING FOR WINDOWS HDR");
            break;
        case kTidRowHdrHighlights:
        {
            static const char *kHlLbl[] = {"LOW", "NORMAL", "HIGH"};
            std::snprintf(buf, sizeof(buf), "HIGHLIGHTS: %s", kHlLbl[std::clamp(s.hdrHighlights.load(), 0, 2)]);
            break;
        }
        case kTidRowHdrPaper:
            if (s.hdrPaperWhite.load() <= 0) std::snprintf(buf, sizeof(buf), "BRIGHTNESS: AUTO");
            else std::snprintf(buf, sizeof(buf), "BRIGHTNESS: %d NITS", s.hdrPaperWhite.load());
            break;
        case kTidRowHdrPeak:
            if (s.hdrPeak.load() <= 0) std::snprintf(buf, sizeof(buf), "PEAK: AUTO");
            else std::snprintf(buf, sizeof(buf), "PEAK: %d NITS", s.hdrPeak.load());
            break;
        case kTidRowHdrColours:
            std::snprintf(buf, sizeof(buf), "COLOURS: %s", s.hdrVivid.load() ? "VIVID" : "NATURAL");
            break;
        case kTidRowFpsCounter:
            std::snprintf(buf, sizeof(buf), "FPS COUNTER: %s", s.showFps.load() ? "ON" : "OFF");
            break;
        case kTidRowResetDefaults:
            std::snprintf(buf, sizeof(buf), "RESET DEFAULTS");
            break;
        case kTidRowFarClip:
            std::snprintf(buf, sizeof(buf), "FAR CLIP: %.1fX", s.farClipMultiplier.load());
            break;
        case kTidRowTerrainRad:
            std::snprintf(buf, sizeof(buf), "TERRAIN DIST: %.1fX", s.terrainChunkRadiusMultiplier.load());
            break;
        case kTidRowActorCull:
            std::snprintf(buf, sizeof(buf), "ACTOR DRAW: %.1fX", s.actorCullMultiplier.load());
            break;
        case kTidRowLodDist:
            std::snprintf(buf, sizeof(buf), "LOD DIST: %.1fX", s.lodDistanceMultiplier.load());
            break;
        case kTidRowForceMaxLod:
            std::snprintf(buf, sizeof(buf), "FORCE MAX LOD: %s", s.forceMaxLOD.load() ? "ON" : "OFF");
            break;
        case kTidRowFogDist:
            std::snprintf(buf, sizeof(buf), "FOG DIST: %.1fX", s.fogDistanceMultiplier.load());
            break;
        case kTidRowDisableFog:
            std::snprintf(buf, sizeof(buf), "DISABLE FOG: %s", s.disableFog.load() ? "ON" : "OFF");
            break;
        default:
            std::snprintf(buf, sizeof(buf), "PC OPTION");
            break;
        }

        const uint32_t slotAddr = kPcStringPoolAddr + (tid - 0x7F00u) * 64u;
        std::memcpy(rdram + (slotAddr & 0x03FFFFFFu), buf, sizeof(buf));
        SET_GPR_U32(ctx, 2, slotAddr);
        ctx->pc = GPR_U32(ctx, 31);
    }

    // Hook for PauseActiveSubMenu (0x2da378): swaps Main Menu table (0x5889A0) to our extended table with QUIT TO DESKTOP.
    void havenPauseActiveSubMenuHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (GPR_U32(ctx, 4) == 0x005889A0u)
        {
            havenMenuInitTables(rdram);
            SET_GPR_U32(ctx, 4, kPcMainMenuTableAddr);
        }
        PauseActiveSubMenu_0x2da378(rdram, ctx, runtime);
    }

    // Hook for DrawPauseMenu (0x2dcda8): handles Left/Right live adjustment on our native PC SETTINGS pages
    // and ensures the Main Menu override pointer (0x737568 -> 0x5889A0) includes QUIT TO DESKTOP.
    void havenDrawPauseMenuHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenMenuRead32(rdram, 0x737568u) == 0x005889A0u)
        {
            havenMenuInitTables(rdram);
            havenMenuWrite32(rdram, 0x737568u, kPcMainMenuTableAddr);
        }
        if (havenMenuRead32(rdram, 0x587F20u) == 0x005889A0u)
        {
            havenMenuInitTables(rdram);
            havenMenuWrite32(rdram, 0x587F20u, kPcMainMenuTableAddr);
        }
        const uint32_t depth = havenMenuRead32(rdram, 0x587F1Cu);
        bool active = false;
        if (depth < 6u)
        {
            const uint32_t tableAddr = havenMenuRead32(rdram, 0x587F20u + depth * 4u);
            if (tableAddr == kPcDisplayTableAddr || tableAddr == kPcQualityTableAddr ||
                tableAddr == kPcViewFogTableAddr || tableAddr == kPcControlsTableAddr ||
                tableAddr == kPcCameraTableAddr || tableAddr == kPcHdrTableAddr ||
                tableAddr == kPcRebind1TableAddr || tableAddr == kPcRebind2TableAddr ||
                tableAddr == kPcRebind3TableAddr)
            {
                active = true;
                const int delta = havenGfxSettings().nativeNavDelta.exchange(0, std::memory_order_relaxed);
                if (delta != 0)
                {
                    const uint32_t selRow = havenMenuRead32(rdram, 0x737048u + depth * 4u);
                    if (havenCyclePcSetting(tableAddr, selRow, delta))
                        havenPlayMenuSfx(rdram, ctx, runtime, 0x11Bu);
                }
            }
        }
        havenGfxSettings().nativePcMenuActive.store(active ? 1 : 0, std::memory_order_relaxed);
        DrawPauseMenu_0x2dcda8(rdram, ctx, runtime);
    }

    inline void havenInstallNativePcMenuHooks(PS2Runtime &runtime)
    {
        const bool ok1 = runtime.registerFunction(0x2e18f8u, havenPauseGameOptionsHook); // Game Options -> adds PC SETTINGS row
        const bool ok2 = runtime.registerFunction(0x2735e8u, havenGetGameStringHook);    // Dynamic labels for PC SETTINGS
        const bool ok3 = runtime.registerFunction(0x2dcda8u, havenDrawPauseMenuHook);    // Left/Right live adjustment
        const bool ok4 = runtime.registerFunction(kPcMenuDispatchAddr, havenPcMenuDispatchHook); // Row accept dispatcher
        const bool ok5 = runtime.registerFunction(0x2da378u, havenPauseActiveSubMenuHook);       // Main menu -> adds QUIT TO DESKTOP
        std::fprintf(stderr, "[haven-pcmenu] native PC SETTINGS hooks: opts=%d str=%d draw=%d disp=%d sub=%d\n",
                     ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0);
    }
}
