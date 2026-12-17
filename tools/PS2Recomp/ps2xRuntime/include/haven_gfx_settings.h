// haven-local: Shared PC graphics, display, view-distance, LOD & fog settings (Items #17, #18, #19+).
// Lock-free atomics shared across main (raylib/ImGui), EE (native Haven menu & hooks), and GS (OpenGL) threads.
#pragma once

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

struct HavenGfxSettings
{
    std::atomic<int> displayMode{0};      // 0 = Windowed, 1 = Borderless Fullscreen, 2 = Exclusive Fullscreen
    std::atomic<int> resPreset{0};        // 0 = PS2 Native (640x448), 1 = 720p, 2 = 1080p, 3 = 1440p, 4 = 4K
    std::atomic<int> windowWidth{640};    // Windowed output width (synced from resPreset or custom)
    std::atomic<int> windowHeight{448};   // Windowed output height (synced from resPreset or custom)
    std::atomic<int> renderScalePct{100}; // Internal render scale %: 50, 75, 100, 125, 150, 200
    std::atomic<int> aspectMode{0};       // 0 = 4:3 (Original), 1 = 16:9, 2 = 16:10, 3 = 21:9, 4 = 32:9, 5 = Auto (match window), 6 = Stretch 4:3 to window
    std::atomic<int> hudKeep43{1};        // 1 = keep 2D HUD / menus / text at 4:3 proportions (centred) in widescreen, 0 = stretch
    std::atomic<float> windowAspect{16.0f / 9.0f}; // runtime: current window aspect (written by the presenter every frame)
    std::atomic<int> presentFilter{1};    // 0 = Nearest (Sharp), 1 = Linear (Smooth)
    std::atomic<int> msaaSamples{1};      // 1 = Off, 2, 4, 8
    std::atomic<int> anisoLevel{1};       // 1 = Off, 2, 4, 8, 16
    std::atomic<int> frameGenMode{0};     // 0 = Off (60 FPS), 1 = 2X (120 FPS), 2 = 3X (180 FPS), 3 = 4X (240 FPS), 4 = Auto (Monitor Hz)
    std::atomic<int> rayTracingMode{0};   // 0 = Off, 1 = Low (SSGI+RTAO+SSR), 2 = High (SSGI+RTAO+SSR)
    std::atomic<int> showFps{0};          // 0 = Off, 1 = On
    // HDR output (haven_hdr.cpp). Needs HDR switched on in Windows; otherwise the normal picture is shown.
    std::atomic<int> hdrMode{0};          // 0 = Off, 1 = On
    std::atomic<int> hdrHighlights{1};    // 0 = Low, 1 = Normal, 2 = High
    std::atomic<int> hdrPaperWhite{0};    // nits of normal white, 0 = Auto (the Windows brightness setting for SDR content)
    std::atomic<int> hdrPeak{0};          // nits of the brightest highlights, 0 = Auto (what the screen reports)
    std::atomic<int> hdrVivid{0};         // 0 = Natural (true colours), 1 = Vivid (the screen's own wide colours)
    std::atomic<int> hdrActive{0};        // runtime: 1 while the window really shows HDR
    std::atomic<int> showDebugOverlay{0}; // 0 = Hidden by default (F1 toggles), 1 = Visible

    // View distance, terrain streaming, actor cull, LOD & hardware fog overrides (0.5f .. 10.0f)
    std::atomic<float> farClipMultiplier{1.0f};
    std::atomic<float> terrainChunkRadiusMultiplier{1.0f};
    std::atomic<float> actorCullMultiplier{1.0f};
    std::atomic<float> lodDistanceMultiplier{1.0f};
    std::atomic<float> fogDistanceMultiplier{1.0f};
    std::atomic<int> forceMaxLOD{0};      // 0 = Off, 1 = Force LOD 0 (highest detail)
    std::atomic<int> disableFog{0};       // 0 = Off, 1 = Disable PS2 distance fog

    std::atomic<int> maxMsaaSupported{1}; // queried from OpenGL GL_MAX_SAMPLES
    std::atomic<int> maxAnisoSupported{1};// queried from OpenGL GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
    std::atomic<int> menuOpen{0};         // 1 = Dev ImGui graphics overlay is open (F2)
    std::atomic<int> menuJustOpened{0};   // 1 = debounce opening X/Enter press for 1 frame
    std::atomic<int> padSuppressFrames{0};// frames to keep guest pad neutral after ImGui menu closes
    std::atomic<int> nativePcMenuActive{0};// 1 = Haven native PC SETTINGS submenu is active
    std::atomic<int> nativeNavDelta{0};   // -1 = Left, +1 = Right pressed while native PC menu is active
    std::atomic<int> quitRequested{0};    // 1 = Quit to Desktop selected on Main Menu

    // Native PC Controller / Keyboard / Mouse settings (Item #12)
    static constexpr int kNumKeyBinds = 20;
    std::atomic<int> promptStyle{0};      // 0 = Auto, 1 = PlayStation, 2 = Xbox, 3 = Keyboard
    std::atomic<int> mouseLookMode{1};    // 0 = Off, 1 = Hold RMB, 2 = Capture (F4)
    std::atomic<float> mouseSensitivity{1.0f}; // 0.25f .. 4.0f
    std::atomic<int> invertMouseY{0};     // 0 = Off, 1 = On
    // Per-camera-mode right-stick / mouse-look inversion (0=Off, 1=Invert X, 2=Invert Y, 3=Invert X+Y)
    std::atomic<int> camInvertOnFoot{0};
    std::atomic<int> camInvertVehicle{0};
    std::atomic<int> camInvertFlight{0};
    std::atomic<int> camInvertAimRail{0};
    // haven-local: PC smooth camera (evens out the game's uneven per-frame camera steps). 0 = Off (original), 1 = Low, 2 = High, 3 = Max
    std::atomic<int> smoothCamera{1};
    std::atomic<int> cameraSpeedPct{57};
    std::atomic<int> stickDeadzonePct{15};// 5 .. 35 (%)
    std::atomic<int> rumbleEnabled{1};    // 0 = Off, 1 = On
    std::atomic<int> lastInputDevice{0};  // 0 = Keyboard/Mouse, 1 = Gamepad (runtime)
    std::atomic<int> lastGamepadStyle{2}; // 1 = PlayStation, 2 = Xbox (runtime)
    std::atomic<int> mouseCaptured{0};    // 1 = cursor locked for mouse look (runtime)
    std::atomic<int> rebindAction{-1};    // -1 = idle, 0..19 = capturing next key/mouse bind
    std::atomic<int> keyBinds[kNumKeyBinds];

    HavenGfxSettings()
    {
        // Defaults (raylib KEY_* codes; negative = mouse buttons -1..-5)
        // 0..11: Cross, Circle, Square, Triangle, L1, R1, L2, R2, L3, R3, Start, Select
        // 12..15: Move Up/Down/Left/Right (Left Stick)
        // 16..19: D-Pad Up/Down/Left/Right
        const int defaults[kNumKeyBinds] = {
            88,  67,  90,  86,   // X, C, Z, V
            81,  69, 340,  51,   // Q, E, LSHIFT, 3
            341, 345, 257, 258,  // LCTRL, RCTRL, ENTER, TAB
            87,  83,  65,  68,   // W, S, A, D
            265, 264, 263, 262   // UP, DOWN, LEFT, RIGHT
        };
        for (int i = 0; i < kNumKeyBinds; ++i)
            keyBinds[i].store(defaults[i], std::memory_order_relaxed);
    }
};

enum HavenPadAction : int
{
    HAVEN_ACT_CROSS = 0,
    HAVEN_ACT_CIRCLE = 1,
    HAVEN_ACT_SQUARE = 2,
    HAVEN_ACT_TRIANGLE = 3,
    HAVEN_ACT_L1 = 4,
    HAVEN_ACT_R1 = 5,
    HAVEN_ACT_L2 = 6,
    HAVEN_ACT_R2 = 7,
    HAVEN_ACT_L3 = 8,
    HAVEN_ACT_R3 = 9,
    HAVEN_ACT_START = 10,
    HAVEN_ACT_SELECT = 11,
    HAVEN_ACT_MOVE_UP = 12,
    HAVEN_ACT_MOVE_DOWN = 13,
    HAVEN_ACT_MOVE_LEFT = 14,
    HAVEN_ACT_MOVE_RIGHT = 15,
    HAVEN_ACT_DPAD_UP = 16,
    HAVEN_ACT_DPAD_DOWN = 17,
    HAVEN_ACT_DPAD_LEFT = 18,
    HAVEN_ACT_DPAD_RIGHT = 19,
};

inline HavenGfxSettings &havenGfxSettings()
{
    static HavenGfxSettings s;
    return s;
}

inline void havenResetKeyBinds()
{
    auto &s = havenGfxSettings();
    const int defaults[HavenGfxSettings::kNumKeyBinds] = {
        88,  67,  90,  86,
        81,  69, 340,  51,
        341, 345, 257, 258,
        87,  83,  65,  68,
        265, 264, 263, 262
    };
    for (int i = 0; i < HavenGfxSettings::kNumKeyBinds; ++i)
        s.keyBinds[i].store(defaults[i], std::memory_order_relaxed);
}

inline const char *havenActionIniKey(int act)
{
    static const char *const kNames[HavenGfxSettings::kNumKeyBinds] = {
        "bindCross", "bindCircle", "bindSquare", "bindTriangle",
        "bindL1", "bindR1", "bindL2", "bindR2",
        "bindL3", "bindR3", "bindStart", "bindSelect",
        "bindMoveUp", "bindMoveDown", "bindMoveLeft", "bindMoveRight",
        "bindDpadUp", "bindDpadDown", "bindDpadLeft", "bindDpadRight"
    };
    return (act >= 0 && act < HavenGfxSettings::kNumKeyBinds) ? kNames[act] : "";
}

inline const char *havenBindName(int code)
{
    switch (code)
    {
    case 0:   return "NONE";
    case -1:  return "LMB";
    case -2:  return "RMB";
    case -3:  return "MMB";
    case -4:  return "MOUSE4";
    case -5:  return "MOUSE5";
    case 32:  return "SPACE";
    case 39:  return "'";
    case 44:  return ",";
    case 45:  return "-";
    case 46:  return ".";
    case 47:  return "/";
    case 59:  return ";";
    case 61:  return "=";
    case 91:  return "[";
    case 92:  return "\\";
    case 93:  return "]";
    case 96:  return "`";
    case 256: return "ESC";
    case 257: return "ENTER";
    case 258: return "TAB";
    case 259: return "BKSP";
    case 260: return "INS";
    case 261: return "DEL";
    case 262: return "RIGHT";
    case 263: return "LEFT";
    case 264: return "DOWN";
    case 265: return "UP";
    case 266: return "PGUP";
    case 267: return "PGDN";
    case 268: return "HOME";
    case 269: return "END";
    case 340: return "LSHIFT";
    case 341: return "LCTRL";
    case 342: return "LALT";
    case 344: return "RSHIFT";
    case 345: return "RCTRL";
    case 346: return "RALT";
    default: break;
    }
    if (code >= '0' && code <= '9')
    {
        static const char *const kDigits[10] = {"0","1","2","3","4","5","6","7","8","9"};
        return kDigits[code - '0'];
    }
    if (code >= 'A' && code <= 'Z')
    {
        static const char *const kAlpha[26] = {
            "A","B","C","D","E","F","G","H","I","J","K","L","M",
            "N","O","P","Q","R","S","T","U","V","W","X","Y","Z"
        };
        return kAlpha[code - 'A'];
    }
    if (code >= 290 && code <= 301)
    {
        static const char *const kFn[12] = {"F1","F2","F3","F4","F5","F6","F7","F8","F9","F10","F11","F12"};
        return kFn[code - 290];
    }
    if (code >= 320 && code <= 329)
    {
        static const char *const kKp[10] = {"KP0","KP1","KP2","KP3","KP4","KP5","KP6","KP7","KP8","KP9"};
        return kKp[code - 320];
    }
    return "KEY";
}

inline float havenClampMult(float v)
{
    return std::clamp(v, 0.5f, 10.0f);
}

inline void havenPresetDimensions(int preset, int &w, int &h)
{
    switch (preset)
    {
    case 1: w = 1280; h = 720;  break;
    case 2: w = 1920; h = 1080; break;
    case 3: w = 2560; h = 1440; break;
    case 4: w = 3840; h = 2160; break;
    default: w = 640; h = 448;  break;
    }
}

inline void havenApplyResPreset(int preset)
{
    if (preset < 0 || preset > 4)
        preset = 0;
    int w = 640, h = 448;
    havenPresetDimensions(preset, w, h);
    auto &s = havenGfxSettings();
    s.resPreset.store(preset, std::memory_order_relaxed);
    s.windowWidth.store(w, std::memory_order_relaxed);
    s.windowHeight.store(h, std::memory_order_relaxed);
}

// Compute uniform internal FBO scale factor relative to PS2 448p base height.
// Returns 1.0f at PS2 Native + 100% scale (exact 1:1 bit-compatible path).
inline float havenGetInternalScale()
{
    const auto &s = havenGfxSettings();
    const int preset = s.resPreset.load(std::memory_order_relaxed);
    const int pct = std::clamp(s.renderScalePct.load(std::memory_order_relaxed), 50, 200);
    int pw = 640, ph = 448;
    havenPresetDimensions(preset, pw, ph);
    if (preset == 0 && pct == 100)
        return 1.0f;
    const float baseScale = static_cast<float>(ph) / 448.0f;
    const float sc = baseScale * (static_cast<float>(pct) / 100.0f);
    return std::clamp(sc, 0.5f, 6.0f);
}

// ---- True widescreen / ultrawide (Item #15) ----------------------------------------------------
// The game keeps drawing into its usual 640-unit PS2 screen space, but with a wider horizontal FOV
// (camera aspect scaled by 1/factor, "Hor+"). The OpenGL targets are made `factor` times wider so no
// detail is lost, and the presenter shows the result at 4:3 * factor. 2D HUD draws are squeezed by
// 1/factor around the screen centre so they keep their 4:3 proportions (tools/haven_widescreen.inl).
constexpr int kHavenAspectModes = 7;

inline float havenAspectModeValue(int mode, float windowAspect)
{
    switch (mode)
    {
    case 1: return 16.0f / 9.0f;
    case 2: return 16.0f / 10.0f;
    case 3: return 21.0f / 9.0f;
    case 4: return 32.0f / 9.0f;
    case 5: return (std::isfinite(windowAspect) && windowAspect > 0.1f) ? windowAspect : (16.0f / 9.0f);
    default: return 4.0f / 3.0f; // 0 = 4:3, 6 = stretch (game itself stays 4:3)
    }
}

// How much wider than 4:3 the game renders (1.0 = original). Clamped to [1, 3] (32:9 = 2.67).
inline float havenWidescreenFactor()
{
    const auto &s = havenGfxSettings();
    const int mode = s.aspectMode.load(std::memory_order_relaxed);
    if (mode <= 0 || mode >= 6)
        return 1.0f;
    const float a = havenAspectModeValue(mode, s.windowAspect.load(std::memory_order_relaxed));
    const float f = std::clamp(a / (4.0f / 3.0f), 1.0f, 3.0f);
    // Auto: quantise so tiny window-size jitter never re-allocates the GL targets.
    return (mode == 5) ? std::round(f * 256.0f) / 256.0f : f;
}

// HUD squeeze factor: 1.0 when the HUD should simply stretch with the picture.
inline float havenHudFactor()
{
    return havenGfxSettings().hudKeep43.load(std::memory_order_relaxed) ? havenWidescreenFactor() : 1.0f;
}

// Aspect ratio the presenter should letterbox/pillarbox to (ignored in mode 6 = stretch to window).
inline float havenPresentAspect()
{
    return (4.0f / 3.0f) * havenWidescreenFactor();
}

// Horizontal internal FBO scale = vertical scale * widescreen factor.
inline float havenGetInternalScaleX()
{
    const float base = havenGetInternalScale();
    const float f = havenWidescreenFactor();
    if (f <= 1.0005f)
        return base;
    return std::clamp(base * f, 0.5f, 16.0f);
}

inline std::filesystem::path havenSettingsPath()
{
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    const std::filesystem::path savesDir = cwd / "saves";
    std::filesystem::create_directories(savesDir, ec);
    return savesDir / "pc_settings.ini";
}

inline std::filesystem::path havenSettingsJsonPath()
{
    std::error_code ec;
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    const std::filesystem::path savesDir = cwd / "saves";
    std::filesystem::create_directories(savesDir, ec);
    return savesDir / "settings.json";
}

inline std::filesystem::path havenLegacySettingsPath()
{
    std::error_code ec;
    return std::filesystem::current_path(ec) / "haven_settings.ini";
}

inline bool havenParseJsonFloat(const std::string &json, const char *key, float &out)
{
    const std::string needle = std::string("\"") + key + "\"";
    const auto pos = json.find(needle);
    if (pos == std::string::npos) return false;
    const auto colon = json.find(':', pos + needle.size());
    if (colon == std::string::npos) return false;
    const char *p = json.c_str() + colon + 1;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == 't') { out = 1.0f; return true; }
    if (*p == 'f') { out = 0.0f; return true; }
    char *endp = nullptr;
    const float v = std::strtof(p, &endp);
    if (endp == p) return false;
    out = v;
    return true;
}

inline void havenLoadGfxSettings()
{
    static std::atomic<bool> loaded{false};
    if (loaded.exchange(true))
        return;

    auto &s = havenGfxSettings();
    std::error_code ec;

    // 1. Load saves/pc_settings.ini (or legacy haven_settings.ini)
    std::filesystem::path path = havenSettingsPath();
    if (!std::filesystem::exists(path, ec))
    {
        const std::filesystem::path legacy = havenLegacySettingsPath();
        if (std::filesystem::exists(legacy, ec))
            path = legacy;
    }

    bool hasWinW = false, hasWinH = false;
    int legacyAspect = -1, newAspect = -1;
    {
        std::ifstream in(path);
        std::string line;
        while (in.is_open() && std::getline(in, line))
        {
            const auto eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = line.substr(0, eq);
            const std::string valStr = line.substr(eq + 1);
            const int v = std::atoi(valStr.c_str());
            const float fv = std::strtof(valStr.c_str(), nullptr);
            if (k == "displayMode")                    s.displayMode.store(std::clamp(v, 0, 2));
            else if (k == "resPreset")                 s.resPreset.store(std::clamp(v, 0, 4));
            else if (k == "windowWidth")               { s.windowWidth.store(std::clamp(v, 320, 7680)); hasWinW = true; }
            else if (k == "windowHeight")              { s.windowHeight.store(std::clamp(v, 240, 4320)); hasWinH = true; }
            else if (k == "renderScalePct")            s.renderScalePct.store(std::clamp(v, 50, 200));
            else if (k == "aspectMode")                legacyAspect = std::clamp(v, 0, 2); // old builds: 0 = 4:3, 1 = 16:9 stretch, 2 = fill
            else if (k == "aspectRatio")               newAspect = std::clamp(v, 0, kHavenAspectModes - 1);
            else if (k == "hudKeep43")                 s.hudKeep43.store(v ? 1 : 0);
            else if (k == "presentFilter")             s.presentFilter.store(v ? 1 : 0);
            else if (k == "msaaSamples")               s.msaaSamples.store((v == 2 || v == 4 || v == 8) ? v : 1);
            else if (k == "anisoLevel")                s.anisoLevel.store((v == 2 || v == 4 || v == 8 || v == 16) ? v : 1);
            else if (k == "frameGenMode")              s.frameGenMode.store(std::clamp(v, 0, 4));
            else if (k == "rayTracingMode")            s.rayTracingMode.store(std::clamp(v, 0, 2));
            else if (k == "showFps")                   s.showFps.store(v ? 1 : 0);
            else if (k == "hdrMode")                   s.hdrMode.store(v ? 1 : 0);
            else if (k == "hdrHighlights")             s.hdrHighlights.store(std::clamp(v, 0, 2));
            else if (k == "hdrPaperWhite")             s.hdrPaperWhite.store(v <= 0 ? 0 : std::clamp(v, 80, 500));
            else if (k == "hdrPeak")                   s.hdrPeak.store(v <= 0 ? 0 : std::clamp(v, 300, 4000));
            else if (k == "hdrVivid")                  s.hdrVivid.store(v ? 1 : 0);
            else if (k == "showDebugOverlay")          s.showDebugOverlay.store(v ? 1 : 0);
            else if (k == "farClipMultiplier")         s.farClipMultiplier.store(havenClampMult(fv));
            else if (k == "terrainChunkRadiusMultiplier") s.terrainChunkRadiusMultiplier.store(havenClampMult(fv));
            else if (k == "actorCullMultiplier")       s.actorCullMultiplier.store(havenClampMult(fv));
            else if (k == "lodDistanceMultiplier")     s.lodDistanceMultiplier.store(havenClampMult(fv));
            else if (k == "fogDistanceMultiplier")     s.fogDistanceMultiplier.store(havenClampMult(fv));
            else if (k == "forceMaxLOD")               s.forceMaxLOD.store(v ? 1 : 0);
            else if (k == "disableFog")                s.disableFog.store(v ? 1 : 0);
            else if (k == "promptStyle")               s.promptStyle.store(std::clamp(v, 0, 3));
            else if (k == "mouseLookMode")             s.mouseLookMode.store(std::clamp(v, 0, 2));
            else if (k == "mouseSensitivity")          s.mouseSensitivity.store(std::clamp(fv, 0.25f, 4.0f));
            else if (k == "invertMouseY")              s.invertMouseY.store(v ? 1 : 0);
            else if (k == "camInvertOnFoot")           s.camInvertOnFoot.store(std::clamp(v, 0, 3));
            else if (k == "camInvertVehicle")          s.camInvertVehicle.store(std::clamp(v, 0, 3));
            else if (k == "camInvertFlight")           s.camInvertFlight.store(std::clamp(v, 0, 3));
            else if (k == "camInvertAimRail")          s.camInvertAimRail.store(std::clamp(v, 0, 3));
            else if (k == "smoothCamera")              s.smoothCamera.store(std::clamp(v, 0, 3));
            else if (k == "cameraSpeedPct")              s.cameraSpeedPct.store(std::clamp(v, 35, 100));
            else if (k == "stickDeadzonePct")          s.stickDeadzonePct.store(std::clamp(v, 5, 35));
            else if (k == "rumbleEnabled")             s.rumbleEnabled.store(v ? 1 : 0);
            else
            {
                for (int bi = 0; bi < HavenGfxSettings::kNumKeyBinds; ++bi)
                {
                    if (k == havenActionIniKey(bi))
                    {
                        s.keyBinds[bi].store(std::clamp(v, -5, 350));
                        break;
                    }
                }
            }
        }
    }

    // 2. Also overlay saves/settings.json if present (supports manual JSON editing)
    {
        std::ifstream jin(havenSettingsJsonPath());
        if (jin.is_open())
        {
            std::string json((std::istreambuf_iterator<char>(jin)), std::istreambuf_iterator<char>());
            float fv = 0.0f;
            if (havenParseJsonFloat(json, "frameGenMode", fv))                 s.frameGenMode.store(std::clamp(static_cast<int>(fv), 0, 4));
            if (havenParseJsonFloat(json, "rayTracingMode", fv))               s.rayTracingMode.store(std::clamp(static_cast<int>(fv), 0, 2));
            if (havenParseJsonFloat(json, "farClipMultiplier", fv))            s.farClipMultiplier.store(havenClampMult(fv));
            if (havenParseJsonFloat(json, "terrainChunkRadiusMultiplier", fv)) s.terrainChunkRadiusMultiplier.store(havenClampMult(fv));
            if (havenParseJsonFloat(json, "actorCullMultiplier", fv))          s.actorCullMultiplier.store(havenClampMult(fv));
            if (havenParseJsonFloat(json, "lodDistanceMultiplier", fv))        s.lodDistanceMultiplier.store(havenClampMult(fv));
            if (havenParseJsonFloat(json, "fogDistanceMultiplier", fv))        s.fogDistanceMultiplier.store(havenClampMult(fv));
            if (havenParseJsonFloat(json, "forceMaxLOD", fv))                  s.forceMaxLOD.store(fv >= 0.5f ? 1 : 0);
            if (havenParseJsonFloat(json, "disableFog", fv))                   s.disableFog.store(fv >= 0.5f ? 1 : 0);
            if (havenParseJsonFloat(json, "promptStyle", fv))                  s.promptStyle.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "mouseLookMode", fv))                s.mouseLookMode.store(std::clamp(static_cast<int>(fv), 0, 2));
            if (havenParseJsonFloat(json, "mouseSensitivity", fv))             s.mouseSensitivity.store(std::clamp(fv, 0.25f, 4.0f));
            if (havenParseJsonFloat(json, "invertMouseY", fv))                 s.invertMouseY.store(fv >= 0.5f ? 1 : 0);
            if (havenParseJsonFloat(json, "camInvertOnFoot", fv))              s.camInvertOnFoot.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "camInvertVehicle", fv))             s.camInvertVehicle.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "camInvertFlight", fv))              s.camInvertFlight.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "camInvertAimRail", fv))             s.camInvertAimRail.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "smoothCamera", fv))                 s.smoothCamera.store(std::clamp(static_cast<int>(fv), 0, 3));
            if (havenParseJsonFloat(json, "cameraSpeedPct", fv))                 s.cameraSpeedPct.store(std::clamp(static_cast<int>(fv), 35, 100));
            if (havenParseJsonFloat(json, "stickDeadzonePct", fv))             s.stickDeadzonePct.store(std::clamp(static_cast<int>(fv), 5, 35));
            if (havenParseJsonFloat(json, "rumbleEnabled", fv))                s.rumbleEnabled.store(fv >= 0.5f ? 1 : 0);
        }
    }

    // The optional slow-camera launcher supplies a starting preset.
    if (const char *speed = std::getenv("PS2X_TURN_PERCENT"))
    {
        const int value = std::atoi(speed);
        if (value >= 35 && value <= 100) s.cameraSpeedPct.store(value);
    }

    if (newAspect >= 0)
        s.aspectMode.store(newAspect);
    else if (legacyAspect >= 0)
        s.aspectMode.store(legacyAspect == 2 ? 6 : legacyAspect);

    if (!hasWinW || !hasWinH)
    {
        int pw = 640, ph = 448;
        havenPresetDimensions(s.resPreset.load(), pw, ph);
        if (!hasWinW) s.windowWidth.store(pw);
        if (!hasWinH) s.windowHeight.store(ph);
    }
}

inline void havenSaveGfxSettings()
{
    const auto &s = havenGfxSettings();
    {
        std::ofstream out(havenSettingsPath(), std::ios::trunc);
        if (out.is_open())
        {
            out << "# Haven: Call of the King PC Settings\n";
            out << "displayMode=" << s.displayMode.load() << "\n";
            out << "resPreset=" << s.resPreset.load() << "\n";
            out << "windowWidth=" << s.windowWidth.load() << "\n";
            out << "windowHeight=" << s.windowHeight.load() << "\n";
            out << "renderScalePct=" << s.renderScalePct.load() << "\n";
            {
                const int am = s.aspectMode.load();
                out << "aspectMode=" << (am == 0 ? 0 : (am == 6 ? 2 : 1)) << "\n"; // legacy key for older builds
                out << "aspectRatio=" << am << "\n";
                out << "hudKeep43=" << s.hudKeep43.load() << "\n";
            }
            out << "presentFilter=" << s.presentFilter.load() << "\n";
            out << "msaaSamples=" << s.msaaSamples.load() << "\n";
            out << "anisoLevel=" << s.anisoLevel.load() << "\n";
            out << "frameGenMode=" << s.frameGenMode.load() << "\n";
            out << "rayTracingMode=" << s.rayTracingMode.load() << "\n";
            out << "showFps=" << s.showFps.load() << "\n";
            out << "hdrMode=" << s.hdrMode.load() << "\n";
            out << "hdrHighlights=" << s.hdrHighlights.load() << "\n";
            out << "hdrPaperWhite=" << s.hdrPaperWhite.load() << "\n";
            out << "hdrPeak=" << s.hdrPeak.load() << "\n";
            out << "hdrVivid=" << s.hdrVivid.load() << "\n";
            out << "showDebugOverlay=" << s.showDebugOverlay.load() << "\n";
            out << "farClipMultiplier=" << s.farClipMultiplier.load() << "\n";
            out << "terrainChunkRadiusMultiplier=" << s.terrainChunkRadiusMultiplier.load() << "\n";
            out << "actorCullMultiplier=" << s.actorCullMultiplier.load() << "\n";
            out << "lodDistanceMultiplier=" << s.lodDistanceMultiplier.load() << "\n";
            out << "fogDistanceMultiplier=" << s.fogDistanceMultiplier.load() << "\n";
            out << "forceMaxLOD=" << s.forceMaxLOD.load() << "\n";
            out << "disableFog=" << s.disableFog.load() << "\n";
            out << "promptStyle=" << s.promptStyle.load() << "\n";
            out << "mouseLookMode=" << s.mouseLookMode.load() << "\n";
            out << "mouseSensitivity=" << s.mouseSensitivity.load() << "\n";
            out << "invertMouseY=" << s.invertMouseY.load() << "\n";
            out << "camInvertOnFoot=" << s.camInvertOnFoot.load() << "\n";
            out << "camInvertVehicle=" << s.camInvertVehicle.load() << "\n";
            out << "camInvertFlight=" << s.camInvertFlight.load() << "\n";
            out << "camInvertAimRail=" << s.camInvertAimRail.load() << "\n";
            out << "smoothCamera=" << s.smoothCamera.load() << "\n";
            out << "cameraSpeedPct=" << s.cameraSpeedPct.load() << "\n";
            out << "stickDeadzonePct=" << s.stickDeadzonePct.load() << "\n";
            out << "rumbleEnabled=" << s.rumbleEnabled.load() << "\n";
            for (int bi = 0; bi < HavenGfxSettings::kNumKeyBinds; ++bi)
                out << havenActionIniKey(bi) << "=" << s.keyBinds[bi].load() << "\n";
        }
    }
    // Keep saves/settings.json synchronized as well
    {
        std::ofstream jout(havenSettingsJsonPath(), std::ios::trunc);
        if (jout.is_open())
        {
            char buf[1536];
            std::snprintf(buf, sizeof(buf),
                "{\n"
                "  \"displayMode\": %d,\n"
                "  \"resPreset\": %d,\n"
                "  \"windowWidth\": %d,\n"
                "  \"windowHeight\": %d,\n"
                "  \"renderScalePct\": %d,\n"
                "  \"aspectMode\": %d,\n"
                "  \"presentFilter\": %d,\n"
                "  \"msaaSamples\": %d,\n"
                "  \"anisoLevel\": %d,\n"
                "  \"frameGenMode\": %d,\n"
                "  \"rayTracingMode\": %d,\n"
                "  \"showFps\": %d,\n"
                "  \"farClipMultiplier\": %.2f,\n"
                "  \"terrainChunkRadiusMultiplier\": %.2f,\n"
                "  \"actorCullMultiplier\": %.2f,\n"
                "  \"lodDistanceMultiplier\": %.2f,\n"
                "  \"fogDistanceMultiplier\": %.2f,\n"
                "  \"forceMaxLOD\": %s,\n"
                "  \"disableFog\": %s,\n"
                "  \"promptStyle\": %d,\n"
                "  \"mouseLookMode\": %d,\n"
                "  \"mouseSensitivity\": %.2f,\n"
                "  \"invertMouseY\": %s,\n"
                "  \"camInvertOnFoot\": %d,\n"
                "  \"camInvertVehicle\": %d,\n"
                "  \"camInvertFlight\": %d,\n"
                "  \"camInvertAimRail\": %d,\n"
                "  \"smoothCamera\": %d,\n"
                "  \"cameraSpeedPct\": %d,\n"
                "  \"stickDeadzonePct\": %d,\n"
                "  \"rumbleEnabled\": %s\n"
                "}\n",
                s.displayMode.load(), s.resPreset.load(), s.windowWidth.load(), s.windowHeight.load(),
                s.renderScalePct.load(), s.aspectMode.load(), s.presentFilter.load(),
                s.msaaSamples.load(), s.anisoLevel.load(), s.frameGenMode.load(), s.rayTracingMode.load(), s.showFps.load(),
                s.farClipMultiplier.load(), s.terrainChunkRadiusMultiplier.load(),
                s.actorCullMultiplier.load(), s.lodDistanceMultiplier.load(),
                s.fogDistanceMultiplier.load(),
                s.forceMaxLOD.load() ? "true" : "false",
                s.disableFog.load() ? "true" : "false",
                s.promptStyle.load(), s.mouseLookMode.load(),
                s.mouseSensitivity.load(),
                s.invertMouseY.load() ? "true" : "false",
                s.camInvertOnFoot.load(), s.camInvertVehicle.load(),
                s.camInvertFlight.load(), s.camInvertAimRail.load(),
                s.smoothCamera.load(),
                s.cameraSpeedPct.load(),
                s.stickDeadzonePct.load(),
                s.rumbleEnabled.load() ? "true" : "false");
            jout << buf;
        }
    }
}
