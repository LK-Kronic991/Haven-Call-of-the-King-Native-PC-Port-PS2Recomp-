// haven-local: In-game PC Graphics & Display Settings menu (Item #17).
// OpenGOAL-style: accessible directly from Haven's Options -> Game Options -> Screen Position
// (via fnPauseCentre 0x2e1730 hook) as well as F2, navigable with Controller, Keyboard, or Mouse.
// Included into ps2_debug_panel.cpp (runs on the main raylib/ImGui thread).
#pragma once

#include "haven_gfx_settings.h"
#define HAVEN_NATIVE_PAD_WITH_RAYLIB
#include "haven_native_pad.inl"
#include <chrono>
#include <cmath>

extern "C" void havenSetSwapInterval(int interval);
int havenActiveGamepad(); // ps2_pad.cpp

namespace
{
    inline void havenApplyDisplayMode(int desired)
    {
        static int appliedMode = 0; // 0 = Windowed, 1 = Borderless, 2 = Exclusive Fullscreen
        if (desired < 0 || desired > 2)
            desired = 0;
        if (desired == appliedMode)
            return;

        if (appliedMode == 1)
        {
            if (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
                ToggleBorderlessWindowed();
        }
        else if (appliedMode == 2)
        {
            if (IsWindowFullscreen())
                ToggleFullscreen();
        }

        if (desired == 1)
        {
            if (!IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
                ToggleBorderlessWindowed();
        }
        else if (desired == 2)
        {
            if (!IsWindowFullscreen())
                ToggleFullscreen();
        }
        appliedMode = desired;
    }

    inline void havenApplyWindowSize(int desiredW, int desiredH, int displayMode)
    {
        static int appliedW = 0, appliedH = 0;
        if (displayMode != 0)
            return; // Only resize window in Windowed mode
        if (desiredW < 320 || desiredH < 240)
            return;
        if (desiredW == appliedW && desiredH == appliedH)
            return;
        const int mon = GetCurrentMonitor();
        const int monW = std::max(640, GetMonitorWidth(mon));
        const int monH = std::max(448, GetMonitorHeight(mon));
        const int maxW = std::max(640, monW - 40);
        const int maxH = std::max(448, monH - 80);
        int cw = desiredW, ch = desiredH;
        if (cw > maxW || ch > maxH)
        {
            const float s = std::min(static_cast<float>(maxW) / static_cast<float>(cw),
                                     static_cast<float>(maxH) / static_cast<float>(ch));
            cw = std::max(640, static_cast<int>(std::lround(cw * s)));
            ch = std::max(448, static_cast<int>(std::lround(ch * s)));
        }
        SetWindowSize(cw, ch);
        SetWindowPosition((monW - cw) / 2, std::max(24, (monH - ch) / 2));
        appliedW = desiredW;
        appliedH = desiredH;
    }

    inline int havenFindGamepad()
    {
        return havenActiveGamepad(); // ps2_pad.cpp: the pad the player last used
    }

    // Returns true if rlImGuiBegin/End should run this frame.
    inline bool havenBeginOverlays(bool &debugVisible, bool &menuVisible, bool &showToast, float &toastAlpha, bool &showFps)
    {
        auto &s = havenGfxSettings();
        if (s.quitRequested.load(std::memory_order_relaxed) != 0)
        {
            haven_pad::stopAllRumble();
            havenSaveGfxSettings();
            std::fflush(stdout);
            std::fflush(stderr);
            CloseWindow();
            std::_Exit(0);
        }
        static bool syncedInitial = false;
        if (!syncedInitial)
        {
            havenLoadGfxSettings();
            debugVisible = (s.showDebugOverlay.load() != 0);
            syncedInitial = true;
        }

        // Tick down post-close pad debounce
        const int sup = s.padSuppressFrames.load(std::memory_order_relaxed);
        if (sup > 0)
            s.padSuppressFrames.store(sup - 1, std::memory_order_relaxed);

        // Sync menu visibility with shared atomic (so Haven's in-game Options menu hook can open it!)
        menuVisible = (s.menuOpen.load(std::memory_order_relaxed) != 0);

        // Global hotkeys
        if (IsKeyPressed(KEY_F1))
        {
            debugVisible = !debugVisible;
            s.showDebugOverlay.store(debugVisible ? 1 : 0);
            havenSaveGfxSettings();
        }
        if (IsKeyPressed(KEY_F2))
        {
            menuVisible = !menuVisible;
            s.menuOpen.store(menuVisible ? 1 : 0);
            if (menuVisible)
                s.menuJustOpened.store(1);
            else
                s.padSuppressFrames.store(10);
        }
        const bool altHeld = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
        if ((altHeld && IsKeyPressed(KEY_ENTER)) || IsKeyPressed(KEY_F11))
        {
            const int cur = s.displayMode.load();
            s.displayMode.store(cur == 0 ? 1 : 0);
            havenSaveGfxSettings();
        }

        havenApplyDisplayMode(s.displayMode.load());
        havenApplyWindowSize(s.windowWidth.load(), s.windowHeight.load(), s.displayMode.load());
        {
            static int s_lastFgMode = -1;
            const int fgMode = std::clamp(s.frameGenMode.load(std::memory_order_relaxed), 0, 4);
            if (fgMode != s_lastFgMode)
            {
                const int hz = GetMonitorRefreshRate(GetCurrentMonitor());
                if (fgMode == 0)
                {
                    // Native 60 FPS with VSync: on a ~60 Hz panel, let VSync pace cleanly
                    // (SetTargetFPS(60) + SwapInterval(1) double-waits and causes frame-pacing judder!).
                    havenSetSwapInterval(1);
                    SetTargetFPS((hz >= 55 && hz <= 65) ? 0 : 60);
                }
                else if (fgMode == 4)
                {
                    // Auto (Monitor Hz): let VSync pace cleanly to the display's exact refresh rate.
                    havenSetSwapInterval(1);
                    SetTargetFPS((hz >= 90 && hz <= 480) ? 0 : 120);
                }
                else
                {
                    // Explicit 2x / 3x / 4x Frame Gen: disable VSync so higher multipliers aren't capped on 60 Hz panels.
                    int wantFps = (fgMode == 1) ? 120 : ((fgMode == 2) ? 180 : 240);
                    havenSetSwapInterval(0);
                    SetTargetFPS(wantFps);
                }
                s_lastFgMode = fgMode;
            }
        }
        haven_pad::tickMainThread();

        // Poll Left/Right for Haven's native in-game PC SETTINGS submenu (#19)
        if (!menuVisible &&
            s.nativePcMenuActive.load(std::memory_order_relaxed) != 0 &&
            s.rebindAction.load(std::memory_order_relaxed) < 0)
        {
            static int lrStickCooldown = 0;
            if (lrStickCooldown > 0) --lrStickCooldown;
            const int gp = havenFindGamepad();
            bool lPress = IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) ||
                          (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            bool rPress = IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) ||
                          (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));
            if (lrStickCooldown == 0 && gp >= 0)
            {
                const float axX = GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_X);
                if (axX < -0.55f) { lPress = true; lrStickCooldown = 14; }
                else if (axX > 0.55f) { rPress = true; lrStickCooldown = 14; }
            }
            if (lPress) s.nativeNavDelta.store(-1, std::memory_order_relaxed);
            else if (rPress) s.nativeNavDelta.store(+1, std::memory_order_relaxed);
        }

        showToast = false; // Player-facing menu is now native inside Options -> Game Options -> PC SETTINGS (#19)
        toastAlpha = 0.0f;
        showFps = (s.showFps.load() != 0);

        return debugVisible || menuVisible || showFps;
    }

    inline void havenDrawGraphicsOverlays(bool &debugVisible, bool &menuVisible, bool showToast, float toastAlpha, bool showFps)
    {
        auto &s = havenGfxSettings();
        if (s.quitRequested.load(std::memory_order_relaxed) != 0)
        {
            haven_pad::stopAllRumble();
            havenSaveGfxSettings();
            std::fflush(stdout);
            std::fflush(stderr);
            CloseWindow();
            std::_Exit(0);
        }

        // 1. Brief startup hint pill (fades out after 5.5 s)
        if (showToast && toastAlpha > 0.01f)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, toastAlpha * 0.88f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
            ImGui::SetNextWindowPos(ImVec2(static_cast<float>(GetScreenWidth()) * 0.5f, 14.0f),
                                    ImGuiCond_Always, ImVec2(0.5f, 0.0f));
            ImGui::Begin("##HavenHintToast", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs);
            ImGui::TextUnformatted("Graphics Settings: Options -> Game Options -> Screen Position (or F2)  |  Alt+Enter: Fullscreen");
            ImGui::End();
            ImGui::PopStyleVar(2);
        }

        // 2. Optional corner FPS counter
        if (showFps)
        {
            ImGui::SetNextWindowPos(ImVec2(10.0f, 10.0f), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.55f);
            ImGui::Begin("##HavenFps", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs);
            ImGui::Text("%d FPS", GetFPS());
            ImGui::End();
        }

        // 3. Haven PC Graphics & Display Settings (Controller + Keyboard + Mouse)
        if (menuVisible)
        {
            static int selRow = 0;
            static int stickCooldown = 0;
            constexpr int kNumRows = 13; // 0..10 settings, 11 Reset Defaults, 12 Back

            bool debounce = (s.menuJustOpened.exchange(0) != 0);
            if (debounce)
            {
                selRow = 0;
                stickCooldown = 12;
            }
            if (stickCooldown > 0)
                --stickCooldown;

            const int gp = havenFindGamepad();
            float axX = 0.0f, axY = 0.0f;
            if (gp >= 0)
            {
                axX = GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_X);
                axY = GetGamepadAxisMovement(gp, GAMEPAD_AXIS_LEFT_Y);
            }

            bool navUp = IsKeyPressed(KEY_UP) || IsKeyPressed(KEY_W) ||
                         (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_UP));
            bool navDown = IsKeyPressed(KEY_DOWN) || IsKeyPressed(KEY_S) ||
                           (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_DOWN));
            bool navLeft = IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_A) ||
                           (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            bool navRight = IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_D) ||
                            (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));
            if (stickCooldown == 0 && gp >= 0)
            {
                if (axY < -0.55f) { navUp = true; stickCooldown = 12; }
                else if (axY > 0.55f) { navDown = true; stickCooldown = 12; }
                else if (axX < -0.55f) { navLeft = true; stickCooldown = 12; }
                else if (axX > 0.55f) { navRight = true; stickCooldown = 12; }
            }

            bool navAccept = !debounce && (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_SPACE) || IsKeyPressed(KEY_X) ||
                                           (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_RIGHT_FACE_DOWN)));
            bool navBack = !debounce && (IsKeyPressed(KEY_ESCAPE) || IsKeyPressed(KEY_C) ||
                                         (gp >= 0 && IsGamepadButtonPressed(gp, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT)));

            if (navUp) selRow = (selRow + kNumRows - 1) % kNumRows;
            if (navDown) selRow = (selRow + 1) % kNumRows;

            const int maxMsaa = s.maxMsaaSupported.load();
            static const int kMsaaVals[] = {1, 2, 4, 8};
            static const char *kMsaaLabels[] = {"Off", "2x MSAA", "4x MSAA", "8x MSAA"};
            int msaaCount = 1;
            for (int i = 1; i < 4; ++i) if (kMsaaVals[i] <= maxMsaa) msaaCount = i + 1;

            const int maxAniso = s.maxAnisoSupported.load();
            static const int kAnisoVals[] = {1, 2, 4, 8, 16};
            static const char *kAnisoLabels[] = {"Off (1x)", "2x", "4x", "8x", "16x"};
            int anisoCount = 1;
            for (int i = 1; i < 5; ++i) if (kAnisoVals[i] <= maxAniso) anisoCount = i + 1;

            static const char *kDispLabels[] = {"Windowed", "Borderless Fullscreen", "Exclusive Fullscreen"};
            static const char *kResLabels[] = {"PS2 (640x448)", "720p (1280x720)", "1080p (1920x1080)", "1440p (2560x1440)", "4K (3840x2160)"};
            static const int kScaleVals[] = {50, 75, 100, 125, 150, 200};
            static const char *kScaleLabels[] = {"0.50x (50%)", "0.75x (75%)", "1.00x (100%)", "1.25x (125%)", "1.50x (150%)", "2.00x (200%)"};
            static const char *kAspLabels[] = {"4:3 (Original)", "16:9", "16:10", "21:9 Ultrawide", "32:9 Super UW", "Auto (Window)", "Stretch 4:3"};
            static const char *kFiltLabels[] = {"Nearest (Sharp)", "Linear (Smooth)"};
            static const char *kFgLabels[] = {"Off (60 FPS)", "2x (120 FPS)", "3x (180 FPS)", "4x (240 FPS)", "Auto (Monitor Hz)"};
            static const char *kRtLabels[] = {"Off", "Low (SSGI+SSR)", "High (SSGI+SSR)"};

            bool changed = false;
            bool closeNow = navBack;

            auto cycleRow = [&](int row, int delta)
            {
                if (row == 0)
                {
                    int v = (s.displayMode.load() + delta + 3) % 3;
                    s.displayMode.store(v);
                    changed = true;
                }
                else if (row == 1)
                {
                    int v = (s.resPreset.load() + delta + 5) % 5;
                    havenApplyResPreset(v);
                    changed = true;
                }
                else if (row == 2)
                {
                    int cur = s.renderScalePct.load(), idx = 2;
                    for (int i = 0; i < 6; ++i) if (kScaleVals[i] == cur) idx = i;
                    idx = (idx + delta + 6) % 6;
                    s.renderScalePct.store(kScaleVals[idx]);
                    changed = true;
                }
                else if (row == 3)
                {
                    int v = (s.aspectMode.load() + delta + kHavenAspectModes) % kHavenAspectModes;
                    s.aspectMode.store(v);
                    changed = true;
                }
                else if (row == 4)
                {
                    int v = (s.presentFilter.load() + delta + 2) % 2;
                    s.presentFilter.store(v);
                    changed = true;
                }
                else if (row == 5)
                {
                    int cur = s.msaaSamples.load(), idx = 0;
                    for (int i = 0; i < msaaCount; ++i) if (kMsaaVals[i] == cur) idx = i;
                    idx = (idx + delta + msaaCount) % msaaCount;
                    s.msaaSamples.store(kMsaaVals[idx]);
                    changed = true;
                }
                else if (row == 6)
                {
                    int cur = s.anisoLevel.load(), idx = 0;
                    for (int i = 0; i < anisoCount; ++i) if (kAnisoVals[i] == cur) idx = i;
                    idx = (idx + delta + anisoCount) % anisoCount;
                    s.anisoLevel.store(kAnisoVals[idx]);
                    changed = true;
                }
                else if (row == 7)
                {
                    s.frameGenMode.store((s.frameGenMode.load() + delta + 5) % 5);
                    changed = true;
                }
                else if (row == 8)
                {
                    s.rayTracingMode.store((s.rayTracingMode.load() + delta + 3) % 3);
                    changed = true;
                }
                else if (row == 9)
                {
                    s.showFps.store(s.showFps.load() ? 0 : 1);
                    changed = true;
                }
                else if (row == 10)
                {
                    debugVisible = !debugVisible;
                    s.showDebugOverlay.store(debugVisible ? 1 : 0);
                    changed = true;
                }
                else if (row == 11 && delta == 0)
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
                    s.showDebugOverlay.store(0);
                    debugVisible = false;
                    changed = true;
                }
                else if (row == 12 && delta == 0)
                {
                    closeNow = true;
                }
            };

            if (navLeft) cycleRow(selRow, -1);
            if (navRight) cycleRow(selRow, +1);
            if (navAccept) cycleRow(selRow, selRow >= 11 ? 0 : +1);

            // Centered OpenGOAL-style PC Graphics Menu
            const float winW = 470.0f;
            ImGui::SetNextWindowSize(ImVec2(winW, 0.0f), ImGuiCond_Always);
            ImGui::SetNextWindowPos(ImVec2(static_cast<float>(GetScreenWidth()) * 0.5f,
                                           static_cast<float>(GetScreenHeight()) * 0.5f),
                                    ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 14.0f));
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.06f, 0.08f, 0.12f, 0.94f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.75f, 0.60f, 0.25f, 0.85f));
            ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.72f, 0.54f, 0.18f, 0.45f));
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.72f, 0.54f, 0.18f, 0.60f));

            bool openFlag = menuVisible;
            if (ImGui::Begin("PC GRAPHICS & DISPLAY OPTIONS", &openFlag,
                             ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
            {
                auto drawOptionRow = [&](int rowIdx, const char *label, const char *value)
                {
                    ImGui::PushID(rowIdx);
                    const bool isSel = (selRow == rowIdx);
                    if (ImGui::Selectable("##row", isSel, ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, 26.0f)))
                    {
                        selRow = rowIdx;
                        cycleRow(rowIdx, +1);
                    }
                    if (ImGui::IsItemHovered())
                        selRow = rowIdx;
                    ImGui::SameLine(10.0f);
                    ImGui::TextColored(isSel ? ImVec4(1.0f, 0.88f, 0.45f, 1.0f) : ImVec4(0.90f, 0.92f, 0.96f, 1.0f),
                                       "%s%s", isSel ? "> " : "  ", label);
                    ImGui::SameLine(winW - 210.0f);
                    if (ImGui::SmallButton("<")) { selRow = rowIdx; cycleRow(rowIdx, -1); }
                    ImGui::SameLine();
                    ImGui::TextColored(isSel ? ImVec4(1.0f, 1.0f, 1.0f, 1.0f) : ImVec4(0.78f, 0.82f, 0.88f, 1.0f),
                                       "%-17s", value);
                    ImGui::SameLine(winW - 52.0f);
                    if (ImGui::SmallButton(">")) { selRow = rowIdx; cycleRow(rowIdx, +1); }
                    ImGui::PopID();
                };

                int scaleIdx = 2;
                for (int i = 0; i < 6; ++i) if (kScaleVals[i] == s.renderScalePct.load()) scaleIdx = i;
                int msaaIdx = 0;
                for (int i = 0; i < msaaCount; ++i) if (kMsaaVals[i] == s.msaaSamples.load()) msaaIdx = i;
                int anisoIdx = 0;
                for (int i = 0; i < anisoCount; ++i) if (kAnisoVals[i] == s.anisoLevel.load()) anisoIdx = i;

                ImGui::SeparatorText("Display");
                drawOptionRow(0, "Display Mode",   kDispLabels[s.displayMode.load() % 3]);
                drawOptionRow(1, "Resolution",     kResLabels[std::clamp(s.resPreset.load(), 0, 4)]);
                drawOptionRow(2, "Render Scale",   kScaleLabels[scaleIdx]);
                drawOptionRow(3, "Aspect Ratio",   kAspLabels[std::clamp(s.aspectMode.load(), 0, kHavenAspectModes - 1)]);
                drawOptionRow(4, "Scaling Filter", kFiltLabels[s.presentFilter.load() ? 1 : 0]);

                ImGui::SeparatorText("Rendering Quality (Live)");
                drawOptionRow(5, "Anti-Aliasing",         kMsaaLabels[msaaIdx]);
                drawOptionRow(6, "Anisotropic Filtering", kAnisoLabels[anisoIdx]);
                drawOptionRow(7, "Frame Generation",      kFgLabels[std::clamp(s.frameGenMode.load(), 0, 4)]);
                drawOptionRow(8, "Ray Tracing (SSRT)",    kRtLabels[std::clamp(s.rayTracingMode.load(), 0, 2)]);

                ImGui::SeparatorText("Overlays");
                drawOptionRow(9,  "Show FPS Counter",     s.showFps.load() ? "On" : "Off");
                drawOptionRow(10, "Runtime Debugger (F1)", debugVisible ? "On" : "Off");

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                auto drawActionRow = [&](int rowIdx, const char *label)
                {
                    ImGui::PushID(rowIdx);
                    const bool isSel = (selRow == rowIdx);
                    if (ImGui::Selectable("##act", isSel, 0, ImVec2(0.0f, 24.0f)))
                    {
                        selRow = rowIdx;
                        cycleRow(rowIdx, 0);
                    }
                    if (ImGui::IsItemHovered())
                        selRow = rowIdx;
                    ImGui::SameLine(10.0f);
                    ImGui::TextColored(isSel ? ImVec4(1.0f, 0.88f, 0.45f, 1.0f) : ImVec4(0.85f, 0.88f, 0.92f, 1.0f),
                                       "%s%s", isSel ? "> " : "  ", label);
                    ImGui::PopID();
                };
                drawActionRow(11, "Reset to Defaults");
                drawActionRow(12, "Back");

                ImGui::Spacing();
                ImGui::TextDisabled("[Up/Down] Select   [Left/Right or X] Change   [O / Esc] Back");
            }
            ImGui::End();
            ImGui::PopStyleColor(4);
            ImGui::PopStyleVar(2);

            if (!openFlag || closeNow)
            {
                menuVisible = false;
                s.menuOpen.store(0);
                s.padSuppressFrames.store(12);
            }
            if (changed)
                havenSaveGfxSettings();
        }
    }
}
