// haven-local: Native PC Controller, Keyboard, Mouse Look & XInput Rumble (Item #12).
// Replaces emulated PS2 SIO2MAN.IRX / PADMAN.IRX with native PC input.
// Set PS2X_NATIVE_PAD=0 to fall back to loading IOP SIO2MAN/PADMAN.
#ifndef HAVEN_NATIVE_PAD_CORE_GUARD
#define HAVEN_NATIVE_PAD_CORE_GUARD

#include "haven_gfx_settings.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" void havenNativePadSetRumbleImpl(int port, uint8_t smallMotor, uint8_t largeMotor);

namespace haven_pad
{
    inline std::string toLowerCopy(std::string s)
    {
        for (char &c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    inline bool envDisabled(const char *name)
    {
        const char *v = std::getenv(name);
        if (!v || !*v) return false;
        const std::string low = toLowerCopy(v);
        return (low == "0" || low == "false" || low == "off" || low == "no");
    }

    inline bool envEnabled(const char *name)
    {
        const char *v = std::getenv(name);
        if (!v || !*v) return false;
        const std::string low = toLowerCopy(v);
        return (low == "1" || low == "true" || low == "on" || low == "yes");
    }

    inline bool enabled()
    {
        static const bool s_on = !envDisabled("PS2X_NATIVE_PAD");
        return s_on;
    }

    inline bool traceEnabled()
    {
        static const bool s_trace = envEnabled("PS2X_PAD_TRACE");
        return s_trace;
    }

    inline bool isPadIrxModule(const char *path)
    {
        if (!path || !*path)
            return false;
        std::string s = toLowerCopy(path);
        const auto semi = s.find(';');
        if (semi != std::string::npos)
            s.resize(semi);
        const auto slash = s.find_last_of("\\/:");
        if (slash != std::string::npos)
            s = s.substr(slash + 1);
        return (s == "sio2man.irx" || s == "xsio2man.irx" ||
                s == "padman.irx"  || s == "xpadman.irx");
    }

    // Shared lock-free mouse-look delta accumulator (written on main/render thread, consumed on EE pad thread).
    struct MouseLookBridge
    {
        std::atomic<int> deltaX100{0}; // accumulated mouse dx * 100
        std::atomic<int> deltaY100{0}; // accumulated mouse dy * 100
        std::atomic<int> mouseLookActive{0};
    };

    inline MouseLookBridge &mouseBridge()
    {
        static MouseLookBridge b;
        return b;
    }

    // Native Windows XInput rumble (implemented in Pad.cpp to avoid <windows.h> in shared headers).
    inline void setRumble(int port, uint8_t smallMotor, uint8_t largeMotor)
    {
        havenNativePadSetRumbleImpl(port, smallMotor, largeMotor);
    }

    inline void stopAllRumble()
    {
        for (int p = 0; p < 4; ++p)
            setRumble(p, 0, 0);
    }

    // Resolve effective prompt style: 1 = PlayStation, 2 = Xbox, 3 = Keyboard
    inline int resolvedPromptStyle()
    {
        const auto &s = havenGfxSettings();
        const int cfg = s.promptStyle.load(std::memory_order_relaxed);
        if (cfg >= 1 && cfg <= 3)
            return cfg;
        if (s.lastInputDevice.load(std::memory_order_relaxed) == 0)
            return 3; // Keyboard/Mouse
        const int gp = s.lastGamepadStyle.load(std::memory_order_relaxed);
        return (gp == 1) ? 1 : 2;
    }

    // Per-camera-mode right-stick / mouse-look inversion (reads active camera from Haven's camera table).
    // Table at 0x527A38 (up to 24 entries, 8 bytes each: [0]=namePtr, [4]=funcPtr); count at 0x527964, active index at 0x527968.
    inline int detectCameraCategory(const uint8_t *rdram)
    {
        if (!rdram)
            return -1;
        uint32_t camCount = 0, activeIdx = 0;
        std::memcpy(&camCount, rdram + 0x527964u, 4);
        std::memcpy(&activeIdx, rdram + 0x527968u, 4);
        if (camCount == 0u || camCount > 24u || activeIdx >= camCount)
            return -1;
        uint32_t namePtr = 0, funcPtr = 0;
        const uint32_t entryAddr = 0x527A38u + activeIdx * 8u;
        std::memcpy(&namePtr, rdram + entryAddr, 4);
        std::memcpy(&funcPtr, rdram + entryAddr + 4u, 4);
        switch (funcPtr)
        {
        // 0: On-Foot (Haven)
        case 0x2a4d08u: // NewCamera
        case 0x2a43d0u: // PointCam
        case 0x2a33d0u: // SpotCam
        case 0x2a8900u: // DropCam
            return 0;
        // 1: Vehicles
        case 0x281cc0u: // VehicleCamera
        case 0x283f40u: // VehicleCamera2
        case 0x2850d8u: // VehicleCamera3
        case 0x250118u: // HoverShipCamera
        case 0x253f48u: // CableCarCamera
        case 0x27f858u: // EscapePodCamera
        case 0x2a8880u: // EscapePodCameraStub
            return 1;
        // 2: Flight / Glider / Craft
        case 0x31a278u: // GliderCamera
        case 0x275d90u: // MntGliderCamera
        case 0x3155d8u: // CraftCamera
            return 2;
        // 3: Aim / Turret / Rail
        case 0x2a42b8u: // AimCam
        case 0x2edf10u: // CannonCamera
        case 0x2a3be8u: // RailCam
            return 3;
        // Cutscenes / menus / non-gameplay: never invert
        case 0x2a88f8u: // CutCam
        case 0x2a3710u: // MovieCam
        case 0x255fe0u: // DialogCamera
        case 0x306918u: // AttractCamera
        case 0x274318u: // HelpCamera
        case 0x3268c8u: // ObservatoryCamera
            return -1;
        default:
            break;
        }
        // Fallback for level/DLL-registered cameras: inspect registered name string
        if (namePtr >= 0x10000u && namePtr < 0x03FF0000u)
        {
            char low[64];
            size_t len = 0;
            while (len + 1 < sizeof(low))
            {
                const char c = static_cast<char>(rdram[namePtr + len]);
                if (c == '\0') break;
                low[len++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
            }
            low[len] = '\0';
            if (std::strstr(low, "rail") || std::strstr(low, "cannon") || std::strstr(low, "aim") || std::strstr(low, "turret"))
                return 3;
            if (std::strstr(low, "glider") || std::strstr(low, "craft") || std::strstr(low, "fly"))
                return 2;
            if (std::strstr(low, "veh") || std::strstr(low, "quad") || std::strstr(low, "boat") || std::strstr(low, "hover"))
                return 1;
        }
        return -1;
    }

    inline void applyCameraInvert(const uint8_t *rdram, int port, uint8_t *data)
    {
        if (port != 0 || !rdram || !data || data[0] != 0u || (data[1] >> 4) != 7u)
            return;
        const auto &s = havenGfxSettings();
        const int inv0 = s.camInvertOnFoot.load(std::memory_order_relaxed);
        const int inv1 = s.camInvertVehicle.load(std::memory_order_relaxed);
        const int inv2 = s.camInvertFlight.load(std::memory_order_relaxed);
        const int inv3 = s.camInvertAimRail.load(std::memory_order_relaxed);
        if ((inv0 | inv1 | inv2 | inv3) == 0)
            return;
        const int cat = detectCameraCategory(rdram);
        int inv = 0;
        if (cat == 0) inv = inv0;
        else if (cat == 1) inv = inv1;
        else if (cat == 2) inv = inv2;
        else if (cat == 3) inv = inv3;
        if (inv & 1)
            data[4] = static_cast<uint8_t>(std::clamp(256 - static_cast<int>(data[4]), 0, 255));
        if (inv & 2)
            data[5] = static_cast<uint8_t>(std::clamp(256 - static_cast<int>(data[5]), 0, 255));
    }
} // namespace haven_pad
#endif // HAVEN_NATIVE_PAD_CORE_GUARD

#if defined(HAVEN_NATIVE_PAD_WITH_RAYLIB) && !defined(HAVEN_NATIVE_PAD_RAYLIB_GUARD)
#define HAVEN_NATIVE_PAD_RAYLIB_GUARD
namespace haven_pad
{
    inline bool isBindDown(int code)
    {
        if (code > 0)
            return IsKeyDown(code);
        if (code < 0 && code >= -5)
            return IsMouseButtonDown(-(code + 1));
        return false;
    }

    inline int detectGamepadStyle(int gamepad)
    {
        const char *name = GetGamepadName(gamepad);
        if (!name || !*name)
            return 2; // Default to Xbox on PC
        const std::string low = toLowerCopy(name);
        if (low.find("dualsense") != std::string::npos ||
            low.find("dualshock") != std::string::npos ||
            low.find("playstation") != std::string::npos ||
            low.find("ps4") != std::string::npos ||
            low.find("ps5") != std::string::npos ||
            low.find("sony") != std::string::npos ||
            low.find("wireless controller") != std::string::npos)
        {
            return 1; // PlayStation
        }
        return 2; // Xbox / XInput
    }

    inline void applyRadialDeadzone(float &x, float &y, float dz)
    {
        const float mag = std::sqrt(x * x + y * y);
        if (mag <= dz || mag < 1e-6f)
        {
            x = 0.0f;
            y = 0.0f;
            return;
        }
        const float scaled = std::min(1.0f, (mag - dz) / std::max(0.01f, 1.0f - dz));
        const float k = scaled / mag;
        x *= k;
        y *= k;
    }

    // Main-thread per-frame update: handles mouse-look capture, mouse delta bridging, and key rebinding.
    inline void tickMainThread()
    {
        if (!IsWindowReady())
            return;

        auto &s = havenGfxSettings();
        auto &mb = mouseBridge();

        const bool inMenu = (s.menuOpen.load(std::memory_order_relaxed) != 0 ||
                             s.nativePcMenuActive.load(std::memory_order_relaxed) != 0);

        // 1. Interactive key/mouse rebind capture (triggered from native REBIND KEYS menu)
        const int rebindAct = s.rebindAction.load(std::memory_order_relaxed);
        if (rebindAct >= 0 && rebindAct < HavenGfxSettings::kNumKeyBinds)
        {
            static int s_rebindGuard = 0;
            if (s_rebindGuard < 4)
            {
                ++s_rebindGuard;
                // Drain any pending press from opening the rebind row
                while (GetKeyPressed() != 0) {}
            }
            else
            {
                int captured = 0;
                if (IsKeyPressed(KEY_ESCAPE))
                {
                    s.rebindAction.store(-1, std::memory_order_relaxed);
                    s.padSuppressFrames.store(12, std::memory_order_relaxed);
                    s_rebindGuard = 0;
                }
                else if (IsKeyPressed(KEY_BACKSPACE))
                {
                    const int defaults[HavenGfxSettings::kNumKeyBinds] = {
                        88,  67,  90,  86,  81,  69, 340,  51,
                        341, 345, 257, 258, 87,  83,  65,  68,
                        265, 264, 263, 262
                    };
                    s.keyBinds[rebindAct].store(defaults[rebindAct], std::memory_order_relaxed);
                    havenSaveGfxSettings();
                    s.rebindAction.store(-1, std::memory_order_relaxed);
                    s.padSuppressFrames.store(12, std::memory_order_relaxed);
                    s_rebindGuard = 0;
                }
                else
                {
                    const int k = GetKeyPressed();
                    if (k > 0 && k != KEY_F1 && k != KEY_F2 && k != KEY_F4 && k != KEY_F9 && k != KEY_F11)
                        captured = k;
                    else if (IsKeyPressed(KEY_LEFT_SHIFT))    captured = KEY_LEFT_SHIFT;
                    else if (IsKeyPressed(KEY_RIGHT_SHIFT))   captured = KEY_RIGHT_SHIFT;
                    else if (IsKeyPressed(KEY_LEFT_CONTROL))  captured = KEY_LEFT_CONTROL;
                    else if (IsKeyPressed(KEY_RIGHT_CONTROL)) captured = KEY_RIGHT_CONTROL;
                    else if (IsKeyPressed(KEY_LEFT_ALT))      captured = KEY_LEFT_ALT;
                    else if (IsKeyPressed(KEY_RIGHT_ALT))     captured = KEY_RIGHT_ALT;
                    else if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT))   captured = -1;
                    else if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT))  captured = -2;
                    else if (IsMouseButtonPressed(MOUSE_BUTTON_MIDDLE)) captured = -3;
                    else if (IsMouseButtonPressed(MOUSE_BUTTON_SIDE))   captured = -4;
                    else if (IsMouseButtonPressed(MOUSE_BUTTON_EXTRA))  captured = -5;

                    if (captured != 0)
                    {
                        s.keyBinds[rebindAct].store(captured, std::memory_order_relaxed);
                        havenSaveGfxSettings();
                        s.rebindAction.store(-1, std::memory_order_relaxed);
                        s.padSuppressFrames.store(14, std::memory_order_relaxed);
                        s_rebindGuard = 0;
                    }
                }
            }
        }
        else
        {
            // Reset guard when idle
        }

        // 2. Mouse Look cursor capture & delta accumulation
        const int mlMode = s.mouseLookMode.load(std::memory_order_relaxed);
        bool wantCapture = false;
        if (mlMode == 2 && !inMenu && IsWindowFocused())
        {
            if (IsKeyPressed(KEY_F4))
            {
                const int cur = s.mouseCaptured.load(std::memory_order_relaxed);
                s.mouseCaptured.store(cur ? 0 : 1, std::memory_order_relaxed);
            }
            wantCapture = (s.mouseCaptured.load(std::memory_order_relaxed) != 0);
        }
        else
        {
            if (s.mouseCaptured.load(std::memory_order_relaxed) != 0)
                s.mouseCaptured.store(0, std::memory_order_relaxed);
        }

        // Cursor: captured for mouse look, shown in the menus, otherwise hidden while it is over the game picture
        // (it still shows over other windows and the desktop). PS2X_SHOW_CURSOR=1 keeps it visible.
        static const bool s_alwaysShow = [] { const char *v = std::getenv("PS2X_SHOW_CURSOR"); return v && v[0] == '1'; }();
        static int s_cursor = 0; // 0 shown, 1 hidden, 2 captured
        const int wantCursor = wantCapture ? 2 : (inMenu || s_alwaysShow) ? 0 : 1;
        if (wantCursor != s_cursor)
        {
            if (s_cursor == 2)
                EnableCursor();
            if (wantCursor == 2)
                DisableCursor();
            else if (wantCursor == 1)
                HideCursor();
            else
                ShowCursor();
            s_cursor = wantCursor;
        }

        const bool holdActive = (mlMode == 1 && !inMenu && IsWindowFocused() && IsMouseButtonDown(MOUSE_BUTTON_RIGHT));
        const bool active = (wantCapture || holdActive);
        mb.mouseLookActive.store(active ? 1 : 0, std::memory_order_relaxed);

        const Vector2 md = GetMouseDelta();
        if (active && (md.x != 0.0f || md.y != 0.0f))
        {
            mb.deltaX100.fetch_add(static_cast<int>(std::lround(md.x * 100.0f)), std::memory_order_relaxed);
            mb.deltaY100.fetch_add(static_cast<int>(std::lround(md.y * 100.0f)), std::memory_order_relaxed);
            s.lastInputDevice.store(0, std::memory_order_relaxed);
        }

        if (inMenu)
            stopAllRumble();
    }
} // namespace haven_pad
#endif // HAVEN_NATIVE_PAD_WITH_RAYLIB

#ifdef HAVEN_NATIVE_PAD_DEFINE_RUMBLE_IMPL
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef NOGDI
#define NOGDI
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <windows.h>
#endif

extern "C" void havenNativePadSetRumbleImpl(int port, uint8_t smallMotor, uint8_t largeMotor)
{
#ifdef _WIN32
    if (port < 0 || port >= 4)
        return;
    auto &s = havenGfxSettings();
    if (s.rumbleEnabled.load(std::memory_order_relaxed) == 0 ||
        s.menuOpen.load(std::memory_order_relaxed) != 0 ||
        s.nativePcMenuActive.load(std::memory_order_relaxed) != 0)
    {
        smallMotor = 0;
        largeMotor = 0;
    }

    struct XInputVibration
    {
        uint16_t wLeftMotorSpeed;
        uint16_t wRightMotorSpeed;
    };
    using FnXInputSetState = DWORD (WINAPI *)(DWORD, XInputVibration *);
    static FnXInputSetState s_fnSetState = []() -> FnXInputSetState {
        HMODULE mod = LoadLibraryA("xinput1_4.dll");
        if (!mod) mod = LoadLibraryA("xinput9_1_0.dll");
        if (!mod) mod = LoadLibraryA("xinput1_3.dll");
        if (!mod) return nullptr;
        return reinterpret_cast<FnXInputSetState>(GetProcAddress(mod, "XInputSetState"));
    }();
    if (!s_fnSetState)
        return;

    static uint16_t s_lastLeft[4] = {0, 0, 0, 0};
    static uint16_t s_lastRight[4] = {0, 0, 0, 0};
    const uint16_t left  = static_cast<uint16_t>(static_cast<uint32_t>(largeMotor) * 257u);
    const uint16_t right = smallMotor ? 45000u : 0u;
    if (left == s_lastLeft[port] && right == s_lastRight[port])
        return;
    s_lastLeft[port] = left;
    s_lastRight[port] = right;

    XInputVibration vib{left, right};
    s_fnSetState(static_cast<DWORD>(port), &vib);
#else
    (void)port; (void)smallMotor; (void)largeMotor;
#endif
}
#endif // HAVEN_NATIVE_PAD_DEFINE_RUMBLE_IMPL
