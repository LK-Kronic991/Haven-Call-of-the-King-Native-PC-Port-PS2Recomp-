#include <cstdio>
#include "Common.h"
#include "Pad.h"
#include "haven_gfx_settings.h" // haven-local (patch 37)
#define HAVEN_NATIVE_PAD_WITH_RAYLIB // haven-local (patch 38)
#define HAVEN_NATIVE_PAD_DEFINE_RUMBLE_IMPL // haven-local (patch 38)
#include "haven_native_pad.inl" // haven-local (patch 38)

namespace ps2_stubs
{
    namespace
    {
        constexpr uint8_t kPadModeDigital = 0x41;
        constexpr uint8_t kPadModeDualShock = 0x73;
        constexpr uint8_t kPadAnalogCenter = 0x80;
        constexpr int32_t kPadTypeDigital = 4;
        constexpr int32_t kPadTypeDualShock = 7;
        constexpr int32_t kPadStateDisconnected = 0;
        constexpr int32_t kPadStateExecCmd = 5;
        constexpr int32_t kPadStateStable = 6;
        constexpr size_t kPadPortCount = 2;
        constexpr size_t kPadSlotCount = 1;
        // libpad2 (scePad2*) talks to dbcman on the IOP; these handlers serve its sockets from the
        // same host input as libpad.
        constexpr int32_t kPad2StateNoLink = 0;
        constexpr int32_t kPad2StateStable = 1;
        constexpr int32_t kPad2ReadSize = 18;          // buttons, four sticks, twelve pressures
        constexpr int32_t kPad2ButtonProfileSize = 4;  // one bit per DualShock 2 input
        constexpr size_t kPad2SocketCount = 8;
        // libvib: a DualShock 2 has a small on/off motor and a large variable one.
        constexpr uint8_t kVibDualShock2Profile = 0x03;
        constexpr int32_t kVibProfileSize = 1;

        constexpr uint16_t kPadBtnSelect = 1u << 0;
        constexpr uint16_t kPadBtnL3 = 1u << 1;
        constexpr uint16_t kPadBtnR3 = 1u << 2;
        constexpr uint16_t kPadBtnStart = 1u << 3;
        constexpr uint16_t kPadBtnUp = 1u << 4;
        constexpr uint16_t kPadBtnRight = 1u << 5;
        constexpr uint16_t kPadBtnDown = 1u << 6;
        constexpr uint16_t kPadBtnLeft = 1u << 7;
        constexpr uint16_t kPadBtnL2 = 1u << 8;
        constexpr uint16_t kPadBtnR2 = 1u << 9;
        constexpr uint16_t kPadBtnL1 = 1u << 10;
        constexpr uint16_t kPadBtnR1 = 1u << 11;
        constexpr uint16_t kPadBtnTriangle = 1u << 12;
        constexpr uint16_t kPadBtnCircle = 1u << 13;
        constexpr uint16_t kPadBtnCross = 1u << 14;
        constexpr uint16_t kPadBtnSquare = 1u << 15;

        struct PadInputState
        {
            uint16_t buttons = 0xFFFF; // active-low
            uint8_t rx = kPadAnalogCenter;
            uint8_t ry = kPadAnalogCenter;
            uint8_t lx = kPadAnalogCenter;
            uint8_t ly = kPadAnalogCenter;
        };

        struct PadPortState
        {
            bool open = false;
            bool analogMode = false;  // real pads power up DIGITAL (CURID=4, mode 0x41)
            bool pressureEnabled = false;
            bool lastUsedOverride = false;
            bool lastUsedBackend = false;
            bool lastReadOk = false;
            uint16_t buttonMask = 0xFFFFu;
            uint32_t dmaAddr = 0u;
            uint32_t reqState = 0u;
            uint32_t transientState = 0u;
            PadInputState lastInput{};
            uint8_t lastData[32]{};
            uint32_t readCount = 0u;
            uint32_t lastReadDataAddr = 0u;
        };

        std::mutex g_padOverrideMutex;
        std::mutex g_padStateMutex;
        bool g_padOverrideEnabled = false;
        PadInputState g_padOverrideState{};
        PadPortState g_padPorts[kPadPortCount]{};

        struct Pad2Socket
        {
            bool open = false;
            int port = 0;
            int slot = 0;
        };
        Pad2Socket g_pad2Sockets[kPad2SocketCount]{};
        int g_padReadLogCount = 0;

        uint8_t axisToByte(float axis)
        {
            axis = std::clamp(axis, -1.0f, 1.0f);
            const float mapped = (axis + 1.0f) * 127.5f;
            return static_cast<uint8_t>(std::lround(mapped));
        }

        void setButton(PadInputState &state, uint16_t mask, bool pressed)
        {
            if (pressed)
            {
                state.buttons = static_cast<uint16_t>(state.buttons & ~mask);
            }
        }

        int findFirstGamepad()
        {
            for (int i = 0; i < 4; ++i)
            {
                if (IsGamepadAvailable(i))
                {
                    return i;
                }
            }
            return -1;
        }

        int findGamepadForPort(int port)
        {
            int found = 0;
            for (int i = 0; i < 4; ++i)
            {
                if (IsGamepadAvailable(i))
                {
                    if (found == port) return i;
                    ++found;
                }
            }
            return -1;
        }

        void applyGamepadState(PadInputState &state, int port)
        {
            if (!IsWindowReady()) return;
            const int gamepad = findGamepadForPort(port);
            if (gamepad < 0) return;

            auto &cfg = havenGfxSettings();
            const float dz = static_cast<float>(std::clamp(cfg.stickDeadzonePct.load(std::memory_order_relaxed), 5, 35)) / 100.0f;

            float lx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X);
            float ly = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y);
            float rx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X);
            float ry = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y);
            haven_pad::applyRadialDeadzone(lx, ly, dz);
            haven_pad::applyRadialDeadzone(rx, ry, dz);
            state.lx = axisToByte(lx);
            state.ly = axisToByte(ly);
            state.rx = axisToByte(rx);
            state.ry = axisToByte(ry);

            const uint16_t prevBtns = state.buttons;
            setButton(state, kPadBtnUp, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_UP));
            setButton(state, kPadBtnDown, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN));
            setButton(state, kPadBtnLeft, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT));
            setButton(state, kPadBtnRight, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));

            setButton(state, kPadBtnCross, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN));
            setButton(state, kPadBtnCircle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT));
            setButton(state, kPadBtnSquare, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT));
            setButton(state, kPadBtnTriangle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP));

            setButton(state, kPadBtnL1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1));
            setButton(state, kPadBtnR1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1));
            const bool l2Axis = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_TRIGGER) > -0.5f;
            const bool r2Axis = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_TRIGGER) > -0.5f;
            setButton(state, kPadBtnL2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2) || l2Axis);
            setButton(state, kPadBtnR2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2) || r2Axis);

            setButton(state, kPadBtnL3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_THUMB));
            setButton(state, kPadBtnR3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_THUMB));

            setButton(state, kPadBtnSelect, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_LEFT));
            setButton(state, kPadBtnStart, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT));

            if (port == 0 && (state.buttons != prevBtns || lx != 0.0f || ly != 0.0f || rx != 0.0f || ry != 0.0f))
            {
                cfg.lastInputDevice.store(1, std::memory_order_relaxed);
                cfg.lastGamepadStyle.store(haven_pad::detectGamepadStyle(gamepad), std::memory_order_relaxed);
            }
        }

        void applyKeyboardState(PadInputState &state, bool allowAnalog, int port)
        {
            if (!IsWindowReady() || port != 0) return;
            auto &cfg = havenGfxSettings();
            auto bindDown = [&](int act) -> bool {
                return haven_pad::isBindDown(cfg.keyBinds[act].load(std::memory_order_relaxed));
            };
            auto isKeyBoundAnywhere = [&](int keyCode) -> bool {
                for (int i = 0; i < HavenGfxSettings::kNumKeyBinds; ++i)
                    if (cfg.keyBinds[i].load(std::memory_order_relaxed) == keyCode) return true;
                return false;
            };

            const uint16_t prevBtns = state.buttons;
            const bool spaceAlias = !isKeyBoundAnywhere(KEY_SPACE) && IsKeyDown(KEY_SPACE);
            const bool escAlias   = !isKeyBoundAnywhere(KEY_ESCAPE) && IsKeyDown(KEY_ESCAPE);

            setButton(state, kPadBtnUp,       bindDown(HAVEN_ACT_DPAD_UP));
            setButton(state, kPadBtnDown,     bindDown(HAVEN_ACT_DPAD_DOWN));
            setButton(state, kPadBtnLeft,     bindDown(HAVEN_ACT_DPAD_LEFT));
            setButton(state, kPadBtnRight,    bindDown(HAVEN_ACT_DPAD_RIGHT));

            setButton(state, kPadBtnCross,    bindDown(HAVEN_ACT_CROSS) || spaceAlias);
            setButton(state, kPadBtnCircle,   bindDown(HAVEN_ACT_CIRCLE) || escAlias);
            setButton(state, kPadBtnSquare,   bindDown(HAVEN_ACT_SQUARE));
            setButton(state, kPadBtnTriangle, bindDown(HAVEN_ACT_TRIANGLE));

            setButton(state, kPadBtnL1,       bindDown(HAVEN_ACT_L1));
            setButton(state, kPadBtnR1,       bindDown(HAVEN_ACT_R1));
            setButton(state, kPadBtnL2,       bindDown(HAVEN_ACT_L2));
            setButton(state, kPadBtnR2,       bindDown(HAVEN_ACT_R2));

            setButton(state, kPadBtnL3,       bindDown(HAVEN_ACT_L3));
            setButton(state, kPadBtnR3,       bindDown(HAVEN_ACT_R3));
            setButton(state, kPadBtnStart,    bindDown(HAVEN_ACT_START));
            setButton(state, kPadBtnSelect,   bindDown(HAVEN_ACT_SELECT));

            bool kbActive = (state.buttons != prevBtns);
            if (!allowAnalog)
            {
                if (kbActive) cfg.lastInputDevice.store(0, std::memory_order_relaxed);
                return;
            }

            float ax = 0.0f, ay = 0.0f;
            if (bindDown(HAVEN_ACT_MOVE_RIGHT)) ax += 1.0f;
            if (bindDown(HAVEN_ACT_MOVE_LEFT))  ax -= 1.0f;
            if (bindDown(HAVEN_ACT_MOVE_DOWN))  ay += 1.0f;
            if (bindDown(HAVEN_ACT_MOVE_UP))    ay -= 1.0f;
            if (ax != 0.0f || ay != 0.0f)
            {
                state.lx = axisToByte(ax);
                state.ly = axisToByte(ay);
                kbActive = true;
            }

            // Mouse look -> right analog stick (rx, ry)
            auto &mb = haven_pad::mouseBridge();
            const int dx100 = mb.deltaX100.exchange(0, std::memory_order_relaxed);
            const int dy100 = mb.deltaY100.exchange(0, std::memory_order_relaxed);
            if (mb.mouseLookActive.load(std::memory_order_relaxed) != 0 && (dx100 != 0 || dy100 != 0))
            {
                const float sens = std::clamp(cfg.mouseSensitivity.load(std::memory_order_relaxed), 0.25f, 4.0f);
                const float invY = cfg.invertMouseY.load(std::memory_order_relaxed) ? -1.0f : 1.0f;
                const float rx = std::clamp((static_cast<float>(dx100) / 100.0f) * 0.085f * sens, -1.0f, 1.0f);
                const float ry = std::clamp((static_cast<float>(dy100) / 100.0f) * 0.085f * sens * invY, -1.0f, 1.0f);
                state.rx = axisToByte(rx);
                state.ry = axisToByte(ry);
                kbActive = true;
            }
            if (kbActive) cfg.lastInputDevice.store(0, std::memory_order_relaxed);
        }

        void resetPadStateLocked()
        {
            for (PadPortState &portState : g_padPorts)
            {
                portState = PadPortState{};
            }
        }

        PadPortState *lookupPadPortStateLocked(int port, int slot)
        {
            if (port < 0 || port >= static_cast<int>(kPadPortCount))
            {
                return nullptr;
            }
            if (slot < 0 || slot >= static_cast<int>(kPadSlotCount))
            {
                return nullptr;
            }
            return &g_padPorts[port];
        }

        void initializePadPortLocked(PadPortState &portState, uint32_t dmaAddr)
        {
            portState.open = true;
            portState.analogMode = false;  // real pads open DIGITAL
            portState.pressureEnabled = false;
            portState.buttonMask = 0xFFFFu;
            portState.dmaAddr = dmaAddr;
            portState.reqState = 0u;
            portState.transientState = 0u;
        }

        void queueExecCmdStateLocked(PadPortState &portState)
        {
            portState.transientState = static_cast<uint32_t>(kPadStateExecCmd);
        }

        uint8_t pressureValue(const PadInputState &state, const PadPortState &portState, uint16_t mask)
        {
            if (!portState.pressureEnabled)
            {
                return 0u;
            }
            if ((portState.buttonMask & mask) == 0u)
            {
                return 0u;
            }
            return ((state.buttons & mask) == 0u) ? 0xFFu : 0u;
        }

        void fillPadStatus(uint8_t *data, const PadInputState &state, const PadPortState &portState)
        {
            std::memset(data, 0, 32);
            data[1] = portState.analogMode ? kPadModeDualShock : kPadModeDigital;
            data[2] = static_cast<uint8_t>(state.buttons & 0xFFu);
            data[3] = static_cast<uint8_t>((state.buttons >> 8) & 0xFFu);
            data[4] = state.rx;
            data[5] = state.ry;
            data[6] = state.lx;
            data[7] = state.ly;
            data[8] = pressureValue(state, portState, kPadBtnRight);
            data[9] = pressureValue(state, portState, kPadBtnLeft);
            data[10] = pressureValue(state, portState, kPadBtnUp);
            data[11] = pressureValue(state, portState, kPadBtnDown);
            data[12] = pressureValue(state, portState, kPadBtnTriangle);
            data[13] = pressureValue(state, portState, kPadBtnCircle);
            data[14] = pressureValue(state, portState, kPadBtnCross);
            data[15] = pressureValue(state, portState, kPadBtnSquare);
            data[16] = pressureValue(state, portState, kPadBtnL1);
            data[17] = pressureValue(state, portState, kPadBtnL2);
            data[18] = pressureValue(state, portState, kPadBtnR1);
            data[19] = pressureValue(state, portState, kPadBtnR2);
        }

        bool readPadPortData(int port, int slot, PS2Runtime *runtime, uint8_t *outData, uint32_t dataAddr)
        {
            if (!outData)
            {
                return false;
            }

            PadPortState portState;
            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                const PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot);
                if (!sharedPortState || !sharedPortState->open)
                {
                    return false;
                }
                portState = *sharedPortState;
            }

            PadInputState state;
            bool useOverride = false;
            {
                std::lock_guard<std::mutex> lock(g_padOverrideMutex);
                if (g_padOverrideEnabled)
                {
                    state = g_padOverrideState;
                    useOverride = true;
                }
            }

            bool usedBackend = false;
            if (!useOverride)
            {
                uint8_t backendData[32]{};
                if (runtime && runtime->padBackend().readState(port, slot, backendData, sizeof(backendData)))
                {
                    state.buttons = static_cast<uint16_t>(backendData[2] | (backendData[3] << 8));
                    state.rx = backendData[4];
                    state.ry = backendData[5];
                    state.lx = backendData[6];
                    state.ly = backendData[7];
                    usedBackend = true;
                }
                else
                {
                    applyGamepadState(state, port);
                    applyKeyboardState(state, portState.analogMode, port);
                }
            }

            fillPadStatus(outData, state, portState);

            {
                std::lock_guard<std::mutex> lock(g_padStateMutex);
                if (PadPortState *sharedPortState = lookupPadPortStateLocked(port, slot))
                {
                    sharedPortState->lastInput = state;
                    std::memcpy(sharedPortState->lastData, outData, sizeof(sharedPortState->lastData));
                    sharedPortState->lastUsedOverride = useOverride;
                    sharedPortState->lastUsedBackend = usedBackend;
                    sharedPortState->lastReadOk = true;
                    sharedPortState->lastReadDataAddr = dataAddr;
                    ++sharedPortState->readCount;
                }
            }

            return true;
        }
    }

    void PadSyncCallback(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    struct HavenPadTrace // haven-local: pad trace
    {
        const char *name;
        R5900Context *ctx;
        uint32_t count, a0, a1, a2;
        HavenPadTrace(const char *n, R5900Context *c, uint32_t k)
            : name(n), ctx(c), count(k), a0(getRegU32(c, 4)), a1(getRegU32(c, 5)), a2(getRegU32(c, 6)) {}
        ~HavenPadTrace()
        {
            if (haven_pad::traceEnabled() && (count <= 20u || (count % 600u) == 0u))
                std::fprintf(stderr, "[haven-pad] %s#%u(0x%x,0x%x,0x%x) -> %d\n", name, count, a0, a1, a2,
                             static_cast<int32_t>(getRegU32(ctx, 2)));
        }
    };

    void scePadEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        setReturnS32(ctx, 1);
    }

    void scePadEnterPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadEnterPressMode", ctx, ++s_havenPadCount};
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = true;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadExitPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->pressureEnabled = false;
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadGetButtonMask(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint16_t mask = portState ? portState->buttonMask : 0xFFFFu;
        setReturnS32(ctx, static_cast<int32_t>(mask));
    }

    void scePadGetDmaStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        const uint32_t dmaAddr = portState ? portState->dmaAddr : getRegU32(ctx, 6);
        setReturnU32(ctx, dmaAddr);
    }

    void scePadGetFrameCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        static std::atomic<uint32_t> frameCount{0};
        setReturnU32(ctx, frameCount++);
    }

    void scePadGetModVersion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Arbitrary non-zero module version.
        setReturnS32(ctx, 0x0200);
    }

    void scePadGetPortMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 2);
    }

    void scePadGetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadGetReqState", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, static_cast<int32_t>(portState ? portState->reqState : 0u));
    }

    void scePadGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // Most games use one slot unless multitap is active.
        setReturnS32(ctx, 1);
    }

    void scePadGetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadGetState", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        int32_t state = kPadStateDisconnected;
        if (portState && portState->open)
        {
            if (portState->transientState != 0u)
            {
                state = static_cast<int32_t>(portState->transientState);
                portState->transientState = 0u;
            }
            else
            {
                state = kPadStateStable;
            }
        }
        setReturnS32(ctx, state);
    }

    void scePadInfoAct(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadInfoAct", ctx, ++s_havenPadCount};
        const int32_t act = static_cast<int32_t>(getRegU32(ctx, 6));
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        if (act < 0)
        {
            setReturnS32(ctx, 2); // small + large motors
            return;
        }
        setReturnS32(ctx, (act < 2) ? 1 : 0);
    }

    void scePadInfoComb(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // No combined modes reported.
        setReturnS32(ctx, 0);
    }

    void scePadInfoMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadInfoMode", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;

        const int32_t infoMode = static_cast<int32_t>(getRegU32(ctx, 6)); // a2
        const int32_t index = static_cast<int32_t>(getRegU32(ctx, 7));    // a3
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        const int32_t currentId = portState->analogMode ? kPadTypeDualShock : kPadTypeDigital;
        switch (infoMode)
        {
        case 1: // PAD_MODECURID
            setReturnS32(ctx, currentId);
            return;
        case 2: // PAD_MODECUREXID
            setReturnS32(ctx, currentId);
            return;
        case 3: // PAD_MODECUROFFS
            setReturnS32(ctx, 0);
            return;
        case 4: // PAD_MODETABLE
            if (index == -1)
            {
                setReturnS32(ctx, 1); // one available mode
            }
            else if (index == 0)
            {
                setReturnS32(ctx, currentId);
            }
            else
            {
                setReturnS32(ctx, 0);
            }
            return;
        default:
            setReturnS32(ctx, 0);
            return;
        }
    }

    void scePadInfoPressMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadInfoPressMode", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                                 static_cast<int>(getRegU32(ctx, 5)));
        setReturnS32(ctx, (portState && portState->open) ? 1 : 0);
    }

    void scePadInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadInit", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
        }
        setReturnS32(ctx, 1);
    }

    void scePadInit2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        scePadInit(rdram, ctx, runtime);
    }

    void scePadPortClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->open = false;
        portState->pressureEnabled = false;
        portState->reqState = 0u;
        portState->transientState = 0u;
        setReturnS32(ctx, 1);
    }

    void scePadPortOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadPortOpen", ctx, ++s_havenPadCount};
        (void)runtime;
        const uint32_t dmaAddr = getRegU32(ctx, 6);
        uint8_t *dmaStr = getMemPtr(rdram, dmaAddr);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || (dmaAddr != 0u && !dmaStr))
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->open = true;
        portState->analogMode = false;     // real pads open DIGITAL
        portState->pressureEnabled = false;
        portState->buttonMask = 0xFFFFu;
        portState->dmaAddr = dmaAddr;
        portState->reqState = 0u;
        portState->transientState = 0u;
        if (dmaStr)
        {
            ps2TraceGuestRangeWrite(rdram, dmaAddr, 32u, "scePadPortOpen", ctx);
            std::memset(dmaStr, 0, 32);
        }
        setReturnS32(ctx, 1);
    }

    void scePadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadRead", ctx, ++s_havenPadCount};
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const int slot = static_cast<int>(getRegU32(ctx, 5));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        uint8_t *data = getMemPtr(rdram, dataAddr);
        if (!data)
        {
            setReturnS32(ctx, 0);
            return;
        }

        ps2TraceGuestRangeWrite(rdram, dataAddr, 32u, "scePadRead", ctx);
        if (!readPadPortData(port, slot, runtime, data, dataAddr))
        {
            setReturnS32(ctx, 0);
            return;
        }
        if (havenGfxSettings().menuOpen.load(std::memory_order_relaxed) != 0 ||
            havenGfxSettings().padSuppressFrames.load(std::memory_order_relaxed) > 0 ||
            havenGfxSettings().rebindAction.load(std::memory_order_relaxed) >= 0) // haven-local (patch 37+38)
        {
            data[2] = 0xFFu; data[3] = 0xFFu;
            data[4] = 0x80u; data[5] = 0x80u; data[6] = 0x80u; data[7] = 0x80u;
        }
        else
        {
            haven_pad::applyCameraInvert(rdram, port, data); // haven-local: per-camera-mode invert
        }

        PS2_IF_AGRESSIVE_LOGS({
            if (g_padReadLogCount < 48)
            {
                const int gamepad = findFirstGamepad();
                const bool gamepadStartPressed =
                    (gamepad >= 0) && IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT);
                const bool startPressed = (data[2] != 0xFFu || data[3] != 0xFFu ||
                                           IsKeyDown(KEY_ENTER) || gamepadStartPressed);
                if (startPressed)
                {
                    const uint32_t guestButtons =
                        (static_cast<uint32_t>(static_cast<uint8_t>(data[2] ^ 0xFFu)) << 8) |
                        static_cast<uint32_t>(static_cast<uint8_t>(data[3] ^ 0xFFu));
                    std::printf("[padread] port=%d slot=%d data2=0x%02x data3=0x%02x guestButtons=0x%04x enter=%d gamepadStart=%d\n",
                                port, slot, data[2], data[3], guestButtons,
                                IsKeyDown(KEY_ENTER) ? 1 : 0, gamepadStartPressed ? 1 : 0);
                    ++g_padReadLogCount;
                }
            }
        });

        {
            static uint32_t s_havenBtnLogs = 0;
            if (haven_pad::traceEnabled() && (data[2] != 0xFFu || data[3] != 0xFFu) && ++s_havenBtnLogs <= 200u)
                std::fprintf(stderr, "[haven-pad] buttons port=%d data2=0x%02x data3=0x%02x\n", port, data[2], data[3]);
        }
        setReturnS32(ctx, 1);
    }

    void scePadReqIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = (state == 0) ? "COMPLETE" : "BUSY";
        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    void scePadSetActAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadSetActAlign", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 1);
    }

    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int port = static_cast<int>(getRegU32(ctx, 4));
        const uint32_t dataAddr = getRegU32(ctx, 6);
        const uint8_t *act = getConstMemPtr(rdram, dataAddr);
        if (act)
            haven_pad::setRumble(port, act[0], act[1]);
        setReturnS32(ctx, 1);
    }

    void scePadSetButtonInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->buttonMask = static_cast<uint16_t>(getRegU32(ctx, 6));
            portState->reqState = 0u;
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetMainMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static uint32_t s_havenPadCount = 0;
        HavenPadTrace havenPadTrace{"scePadSetMainMode", ctx, ++s_havenPadCount};
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (!portState || !portState->open)
        {
            setReturnS32(ctx, 0);
            return;
        }

        portState->analogMode = (getRegU32(ctx, 6) != 0u);
        portState->reqState = 0u;
        queueExecCmdStateLocked(*portState);
        setReturnS32(ctx, 1);
    }

    void scePadSetReqState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(static_cast<int>(getRegU32(ctx, 4)),
                                                           static_cast<int>(getRegU32(ctx, 5)));
        if (portState && portState->open)
        {
            portState->reqState = static_cast<uint32_t>(getRegU32(ctx, 6) ? 1u : 0u);
            queueExecCmdStateLocked(*portState);
        }
        setReturnS32(ctx, 1);
    }

    void scePadSetVrefParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 1);
    }

    void scePadSetWarningLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        setReturnS32(ctx, 0);
    }

    void scePadStateIntToStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t state = getRegU32(ctx, 4);
        const uint32_t strAddr = getRegU32(ctx, 5);
        char *buf = reinterpret_cast<char *>(getMemPtr(rdram, strAddr));
        if (!buf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        const char *text = "UNKNOWN";
        if (state == 6)
        {
            text = "STABLE";
        }
        else if (state == 1)
        {
            text = "FINDPAD";
        }
        else if (state == 5)
        {
            text = "EXECCMD";
        }
        else if (state == 0)
        {
            text = "DISCONNECTED";
        }

        std::strncpy(buf, text, 31);
        buf[31] = '\0';
        setReturnS32(ctx, 0);
    }

    void scePad2Init(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            resetPadStateLocked();
            for (Pad2Socket &socket : g_pad2Sockets)
            {
                socket = Pad2Socket{};
            }
        }
        setReturnS32(ctx, 1);
    }

    void scePad2End(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        scePad2Init(rdram, ctx, runtime);
    }

    void scePad2CreateSocket(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        // scePad2SocketParam: { int option; int port; int slot; int number; }
        const uint32_t paramAddr = getRegU32(ctx, 4);
        const uint8_t *param = getConstMemPtr(rdram, paramAddr);
        if (!param)
        {
            setReturnS32(ctx, -1);
            return;
        }

        int32_t port = 0;
        int32_t slot = 0;
        std::memcpy(&port, param + 4, sizeof(port));
        std::memcpy(&slot, param + 8, sizeof(slot));

        std::lock_guard<std::mutex> lock(g_padStateMutex);
        PadPortState *portState = lookupPadPortStateLocked(port, slot);
        if (!portState)
        {
            setReturnS32(ctx, -1);
            return;
        }

        for (size_t i = 0; i < kPad2SocketCount; ++i)
        {
            Pad2Socket &socket = g_pad2Sockets[i];
            if (socket.open)
            {
                continue;
            }
            socket = Pad2Socket{true, port, slot};
            initializePadPortLocked(*portState, getRegU32(ctx, 5));
            // dbcman drives the DualShock 2 in analog mode with pressure reporting from the start.
            portState->analogMode = true;
            portState->pressureEnabled = true;
            setReturnS32(ctx, static_cast<int32_t>(i));
            return;
        }
        setReturnS32(ctx, -1);
    }

    void scePad2DeleteSocket(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t index = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        if (index >= kPad2SocketCount || !g_pad2Sockets[index].open)
        {
            setReturnS32(ctx, 0);
            return;
        }
        g_pad2Sockets[index] = Pad2Socket{};
        setReturnS32(ctx, 1);
    }

    void scePad2GetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const uint32_t index = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const bool open = index < kPad2SocketCount && g_pad2Sockets[index].open;
        setReturnS32(ctx, open ? kPad2StateStable : kPad2StateNoLink);
    }

    void scePad2GetButtonProfile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t index = getRegU32(ctx, 4);
        uint8_t *profile = getMemPtr(rdram, getRegU32(ctx, 5));
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            if (index >= kPad2SocketCount || !g_pad2Sockets[index].open || !profile)
            {
                setReturnS32(ctx, 0);
                return;
            }
        }
        std::memset(profile, 0xFF, kPad2ButtonProfileSize);
        setReturnS32(ctx, kPad2ButtonProfileSize);
    }

    void scePad2Read(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t index = getRegU32(ctx, 4);
        const uint32_t dataAddr = getRegU32(ctx, 5);
        uint8_t *data = getMemPtr(rdram, dataAddr);

        Pad2Socket socket;
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            if (index < kPad2SocketCount)
            {
                socket = g_pad2Sockets[index];
            }
        }

        // libpad2 data is libpad's status block without the two-byte header.
        uint8_t status[32]{};
        if (!socket.open || !data || !readPadPortData(socket.port, socket.slot, runtime, status, dataAddr))
        {
            setReturnS32(ctx, 0);
            return;
        }
        ps2TraceGuestRangeWrite(rdram, dataAddr, kPad2ReadSize, "scePad2Read", ctx);
        std::memcpy(data, status + 2, kPad2ReadSize);
        setReturnS32(ctx, kPad2ReadSize);
    }

    void sceVibGetProfile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        // Games size the actuator data they send from this return value, so it must never be negative
        // garbage: a failed dbcman RPC here makes sceVibSetActParam overrun its stack buffer.
        const uint32_t index = getRegU32(ctx, 4);
        uint8_t *profile = getMemPtr(rdram, getRegU32(ctx, 5));
        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            if (index >= kPad2SocketCount || !g_pad2Sockets[index].open || !profile)
            {
                setReturnS32(ctx, 0);
                return;
            }
        }
        profile[0] = kVibDualShock2Profile;
        setReturnS32(ctx, kVibProfileSize);
    }

    void sceVibSetActParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        // No host rumble yet; accept the motor values so the game's actuator updates succeed.
        const uint32_t index = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_padStateMutex);
        const bool open = index < kPad2SocketCount && g_pad2Sockets[index].open;
        setReturnS32(ctx, open ? 1 : 0);
    }

    PadDebugSnapshot getPadDebugSnapshot()
    {
        PadDebugSnapshot snapshot{};
        {
            std::lock_guard<std::mutex> lock(g_padOverrideMutex);
            snapshot.overrideEnabled = g_padOverrideEnabled;
            snapshot.overrideButtons = g_padOverrideState.buttons;
            snapshot.overrideRx = g_padOverrideState.rx;
            snapshot.overrideRy = g_padOverrideState.ry;
            snapshot.overrideLx = g_padOverrideState.lx;
            snapshot.overrideLy = g_padOverrideState.ly;
        }

        {
            std::lock_guard<std::mutex> lock(g_padStateMutex);
            snapshot.readLogCount = g_padReadLogCount;
            for (size_t port = 0; port < kPadDebugPortCount; ++port)
            {
                for (size_t slot = 0; slot < kPadDebugSlotCount; ++slot)
                {
                    const PadPortState &src = g_padPorts[port];
                    PadDebugPortSnapshot &dst = snapshot.ports[port][slot];
                    dst.open = src.open;
                    dst.analogMode = src.analogMode;
                    dst.pressureEnabled = src.pressureEnabled;
                    dst.lastUsedOverride = src.lastUsedOverride;
                    dst.lastUsedBackend = src.lastUsedBackend;
                    dst.lastReadOk = src.lastReadOk;
                    dst.buttonMask = src.buttonMask;
                    dst.lastButtons = src.lastInput.buttons;
                    dst.dmaAddr = src.dmaAddr;
                    dst.reqState = src.reqState;
                    dst.readCount = src.readCount;
                    dst.lastReadDataAddr = src.lastReadDataAddr;
                    dst.rx = src.lastInput.rx;
                    dst.ry = src.lastInput.ry;
                    dst.lx = src.lastInput.lx;
                    dst.ly = src.lastInput.ly;
                    std::memcpy(dst.lastData, src.lastData, sizeof(dst.lastData));
                }
            }
        }
        return snapshot;
    }

    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry)
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = true;
        g_padOverrideState.buttons = buttons;
        g_padOverrideState.lx = lx;
        g_padOverrideState.ly = ly;
        g_padOverrideState.rx = rx;
        g_padOverrideState.ry = ry;
    }

    void clearPadOverrideState()
    {
        std::lock_guard<std::mutex> lock(g_padOverrideMutex);
        g_padOverrideEnabled = false;
        g_padOverrideState = PadInputState{};
    }
}
