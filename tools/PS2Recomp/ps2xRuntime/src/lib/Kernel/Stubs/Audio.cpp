#include "Common.h"
#include "Audio.h"
#include "Syscalls/RPC.h" // haven-local
#include <atomic>
extern std::atomic<uint64_t> g_havenSdRemoteCount; // haven-local (MPEG.cpp)
extern "C" { // haven-local (patch 34: tools/haven_fmv_audio.inl)
    bool havenFmvAudioEnabled();
    void havenFmvAudioSetParam(uint32_t reg, uint32_t val);
    uint32_t havenFmvAudioBlockTrans(uint32_t mode, uint32_t iopBuf, uint32_t size, uint32_t startAddr);
    uint32_t havenFmvAudioBlockTransStatus();
}

namespace ps2_stubs
{
    namespace
    {
        // haven-local (tools/haven_sdremote.inl, inserted into Kernel/Stubs/Audio.cpp by
        // apply_runtime_patches.py 31): Haven's EE-side libsdr (sceSdRemoteInit / sceSdRemote /
        // sceSdTransToIOP / sceSdCallBack at 0x3462e0..0x34661c of game.elf) done the way the game's own
        // code does it: SIF RPC to SID 0x80000701, served by SDRDRV.IRX on the emulated IOP, whose libsd
        // drives the emulated SPU2 (BlockTrans = AutoDMA PCM streaming for the PSS movie sound).
        // The guest's static data is used as-is (RPC buffer 0x771d00, client data 0x771d40, DMA
        // descriptor 0x771bc0, callback pointers around 0x59d340), so the guest's _sdrCB / callback
        // thread (recompiled) still finds everything where it expects it.
        // PS2X_SDREMOTE_HLE=1: old fake stubs (nothing reaches the IOP).
        constexpr uint32_t kHavenSdrCode = 0x00346420u;     // sceSdRemote: addiu sp, sp, -0xd0
        constexpr uint32_t kHavenSdrCodeWord = 0x27BDFF30u;
        constexpr uint32_t kHavenSdrBuf = 0x00771D00u;      // int buf[16]
        constexpr uint32_t kHavenSdrClient = 0x00771D40u;   // sceSifClientData
        constexpr uint32_t kHavenSdrDmaDesc = 0x00771BC0u;  // sceSifDmaData
        constexpr uint32_t kHavenSdrCallback = 0x0059D340u; // end function for asynchronous calls
        constexpr uint32_t kHavenSdrSid = 0x80000701u;

        uint32_t havenSdrRead(uint8_t *rdram, uint32_t addr)
        {
            uint32_t v = 0u;
            if (const uint8_t *p = getConstMemPtr(rdram, addr))
                std::memcpy(&v, p, 4);
            return v;
        }
        void havenSdrWrite(uint8_t *rdram, uint32_t addr, uint32_t v)
        {
            if (uint8_t *p = getMemPtr(rdram, addr))
                std::memcpy(p, &v, 4);
        }

        bool havenSdrEnabled(uint8_t *rdram)
        {
            static int s_state = -1; // -1 unknown, 0 off, 1 on
            if (s_state < 0)
            {
                const char *e = std::getenv("PS2X_SDREMOTE_HLE");
                const bool hle = e && e[0] != '\0' && e[0] != '0';
                const bool codeMatches = havenSdrRead(rdram, kHavenSdrCode) == kHavenSdrCodeWord;
                s_state = (!hle && codeMatches) ? 1 : 0;
                if (s_state && ::havenFmvAudioEnabled())
                {
                    std::fprintf(stderr, "[haven-sdr] sceSdRemote native FMV audio (PS2X_FMV_AUDIO=iop for IOP SDRDRV.IRX)\n");
                }
                else
                {
                    std::fprintf(stderr, "[haven-sdr] sceSdRemote %s\n",
                                 s_state ? "via SDRDRV.IRX on the IOP (PS2X_SDREMOTE_HLE=1 = old stub)"
                                         : (hle ? "fake stub (PS2X_SDREMOTE_HLE=1)" : "fake stub (unexpected game code)"));
                }
            }
            return s_state == 1;
        }

        // Saves the registers a call into a runtime SIF function changes; restores them afterwards.
        struct HavenSdrRegs
        {
            R5900Context *ctx;
            uint32_t saved[32];
            explicit HavenSdrRegs(R5900Context *c) : ctx(c)
            {
                for (int r = 0; r < 32; ++r)
                    saved[r] = getRegU32(c, r);
            }
            void restore()
            {
                for (int r : {4, 5, 6, 7, 8, 9, 10, 11, 29})
                    SET_GPR_U32(ctx, r, saved[r]);
            }
        };

        bool havenSdrBind(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (havenSdrRead(rdram, kHavenSdrClient + 0x24u) != 0u) // cd.server
                return true;
            HavenSdrRegs regs(ctx);
            SET_GPR_U32(ctx, 4, kHavenSdrClient);
            SET_GPR_U32(ctx, 5, kHavenSdrSid);
            SET_GPR_U32(ctx, 6, 0u);
            ps2_syscalls::SifBindRpc(rdram, ctx, runtime);
            regs.restore();
            return havenSdrRead(rdram, kHavenSdrClient + 0x24u) != 0u;
        }

        // sceSifCallRpc(cd, fno, mode, send, ssize, recv, rsize, endfunc, edata) with edata at sp[0]
        void havenSdrCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t fno, uint32_t mode,
                          uint32_t send, uint32_t ssize, uint32_t recv, uint32_t rsize, uint32_t endFunc, uint32_t endData)
        {
            HavenSdrRegs regs(ctx);
            const uint32_t sp = (regs.saved[29] - 0xD0u) & ~0xFu; // the guest function's own stack frame
            havenSdrWrite(rdram, sp, endData);
            SET_GPR_U32(ctx, 29, sp);
            SET_GPR_U32(ctx, 4, kHavenSdrClient);
            SET_GPR_U32(ctx, 5, fno);
            SET_GPR_U32(ctx, 6, mode);
            SET_GPR_U32(ctx, 7, send);
            SET_GPR_U32(ctx, 8, ssize);
            SET_GPR_U32(ctx, 9, recv);
            SET_GPR_U32(ctx, 10, rsize);
            SET_GPR_U32(ctx, 11, endFunc);
            ps2_syscalls::SifCallRpc(rdram, ctx, runtime);
            regs.restore();
        }
    }

    // Returns true when the call was handled (v0 set); false = use the old stub.
    bool havenSdRemoteInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenSdrEnabled(rdram))
            return false;
        if (::havenFmvAudioEnabled())
        {
            setReturnS32(ctx, 0);
            return true;
        }
        {
            HavenSdrRegs regs(ctx);
            SET_GPR_U32(ctx, 4, 0u);
            ps2_syscalls::SifInitRpc(rdram, ctx, runtime);
            regs.restore();
        }
        // The guest retries the bind until SDRDRV's server is up; the IOP does not run inside this call, so
        // bind once here and again on the first sceSdRemote if needed.
        const bool bound = havenSdrBind(rdram, ctx, runtime);
        std::fprintf(stderr, "[haven-sdr] sceSdRemoteInit: SDRDRV server %s\n", bound ? "bound" : "not up yet (bind on first call)");
        setReturnS32(ctx, 0);
        return true;
    }

    bool havenSdRemote(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenSdrEnabled(rdram))
            return false;
        ::g_havenSdRemoteCount.fetch_add(1u, std::memory_order_relaxed);
        if (::havenFmvAudioEnabled())
        {
            const uint32_t cmd = getRegU32(ctx, 5);
            const uint32_t a2 = getRegU32(ctx, 6);
            const uint32_t a3 = getRegU32(ctx, 7);
            const uint32_t t0 = getRegU32(ctx, 8);
            const uint32_t t1 = getRegU32(ctx, 9);
            const uint32_t t2 = getRegU32(ctx, 10);
            uint32_t result = 0u;
            if (cmd == 0x8010u) // SetParam
            {
                ::havenFmvAudioSetParam(a2, a3);
            }
            else if (cmd == 0x80E0u) // BlockTrans
            {
                result = ::havenFmvAudioBlockTrans(a3, t0, t1, t2);
            }
            else if (cmd == 0x8100u) // BlockTransStatus
            {
                result = ::havenFmvAudioBlockTransStatus();
            }
            else if (cmd == 0x80D0u) // VoiceTrans
            {
                result = ((a3 & 1u) != 0u) ? 0u : t2;
            }
            else if (cmd == 0x80F0u) // VoiceTransStatus
            {
                result = 1u;
            }
            setReturnU32(ctx, result);
            return true;
        }
        if (!havenSdrBind(rdram, ctx, runtime))
            return false; // server not registered (yet): keep the old behaviour for this call

        const uint32_t arg = getRegU32(ctx, 4);
        const uint32_t cmd = getRegU32(ctx, 5);
        // buf[0] = &buf; buf[1..6] = the six arguments after the command (a2, a3, t0, t1, t2, t3)
        const uint32_t buf = kHavenSdrBuf;
        havenSdrWrite(rdram, buf, buf);
        const int argRegs[6] = {6, 7, 8, 9, 10, 11};
        for (int i = 0; i < 6; ++i)
            havenSdrWrite(rdram, buf + 4u + 4u * static_cast<uint32_t>(i), getRegU32(ctx, argRegs[i]));
        const uint32_t b1 = havenSdrRead(rdram, buf + 4u), b2 = havenSdrRead(rdram, buf + 8u), b3 = havenSdrRead(rdram, buf + 12u);

        uint32_t mode = 0u, endFunc = 0u;
        if (arg == 0u) // asynchronous: completion through the callback set with sceSdCallBack
        {
            mode = 1u;
            endFunc = havenSdrRead(rdram, kHavenSdrCallback);
        }

        if (cmd == 0x8160u) // callback registration: remembered for _sdrCB
        {
            if (b1 == 0u)
            {
                havenSdrWrite(rdram, 0x0059D35Cu, b3);
                havenSdrWrite(rdram, 0x0059D350u, b2);
            }
            else
            {
                havenSdrWrite(rdram, 0x0059D360u, b3);
                havenSdrWrite(rdram, 0x0059D354u, b2);
            }
        }
        else if (cmd == 0x8170u)
        {
            havenSdrWrite(rdram, 0x0059D364u, b2);
            havenSdrWrite(rdram, 0x0059D358u, b1);
        }

        uint32_t result = 0u;
        if (cmd == 0x8130u || cmd == 0x81A0u || cmd == 0x81B0u)
        {
            havenSdrCall(rdram, ctx, runtime, cmd | b1, mode, b2, 0x40u, buf, 0x40u, endFunc, havenSdrRead(rdram, buf));
            result = havenSdrRead(rdram, buf);
        }
        else if (cmd == 0x8140u)
        {
            havenSdrCall(rdram, ctx, runtime, b1 | 0x8140u, mode, buf, 0x40u, b2, 0x40u, endFunc, b2);
            result = 0u; // the guest returns an unrelated saved register here
        }
        else if (cmd - 0x9000u < 0xF1u)
        {
            havenSdrCall(rdram, ctx, runtime, cmd, mode, b1, b2, buf, 0x10u, endFunc, buf);
            result = havenSdrRead(rdram, buf);
        }
        else
        {
            havenSdrCall(rdram, ctx, runtime, cmd, mode, buf, 0x40u, buf, 0x10u, endFunc, buf);
            result = havenSdrRead(rdram, buf);
        }
        setReturnU32(ctx, result);
        return true;
    }

    // sceSdTransToIOP(src, dst, size, mode): one SIF DMA, waited for when mode == 1, -1 when mode == 0
    bool havenSdTransToIOP(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenSdrEnabled(rdram))
            return false;
        const uint32_t src = getRegU32(ctx, 4), dst = getRegU32(ctx, 5), size = getRegU32(ctx, 6), mode = getRegU32(ctx, 7);
        if (mode == 0u)
        {
            setReturnS32(ctx, -1);
            return true;
        }
        if (::havenFmvAudioEnabled())
        {
            setReturnS32(ctx, 0);
            return true;
        }
        havenSdrWrite(rdram, kHavenSdrDmaDesc + 0u, src);
        havenSdrWrite(rdram, kHavenSdrDmaDesc + 4u, dst);
        havenSdrWrite(rdram, kHavenSdrDmaDesc + 8u, size);
        havenSdrWrite(rdram, kHavenSdrDmaDesc + 12u, 0u);
        HavenSdrRegs regs(ctx);
        SET_GPR_U32(ctx, 4, kHavenSdrDmaDesc);
        SET_GPR_U32(ctx, 5, 1u);
        sceSifSetDma(rdram, ctx, runtime); // transfers complete immediately in this runtime
        const uint32_t id = getRegU32(ctx, 2);
        regs.restore();
        setReturnS32(ctx, id == 0u ? -1 : 0);
        return true;
    }

    // sceSdCallBack(func): set the end function for asynchronous calls, return the previous one
    bool havenSdCallBack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        if (!havenSdrEnabled(rdram))
            return false;
        const uint32_t previous = havenSdrRead(rdram, kHavenSdrCallback);
        havenSdrWrite(rdram, kHavenSdrCallback, getRegU32(ctx, 4));
        setReturnU32(ctx, previous);
        return true;
    }

    namespace
    {
        constexpr uint32_t kLibSdCmdSetParam = 0x8010u;
        constexpr uint32_t kLibSdCmdVoiceTrans = 0x80D0u;
        constexpr uint32_t kLibSdCmdBlockTrans = 0x80E0u;
        constexpr uint32_t kLibSdCmdVoiceTransStatus = 0x80F0u;
        constexpr uint32_t kLibSdCmdBlockTransStatus = 0x8100u;
        constexpr uint32_t kAudioPositionMask = 0x00FFFFFFu;
        constexpr uint32_t kAudioTransferUnit = 1024u;
        constexpr uint32_t kLibSdCoreCount = 2u;
        constexpr uint32_t kLibSdTransModeIo = 0x08u;
        constexpr uint32_t kLibSdTransDirectionMask = 0x03u;
        constexpr uint32_t kLibSdTransStop = 0x02u;
        constexpr uint32_t kLibSdTransLoop = 0x10u;

        struct VoiceTransferState
        {
            uint32_t sourceAddress = 0u;
            uint32_t destinationAddress = 0u;
            uint32_t size = 0u;
            uint16_t mode = 0u;
            bool completed = true;
        };

        struct BlockTransferState
        {
            uint32_t base = 0u;
            uint32_t size = 0u;
            uint32_t pauseBase = 0u;
            uint32_t offset = 0u;
            uint32_t statusTraceCount = 0u;
            uint16_t mode = 0u;
            bool active = false;
            bool loop = false;
        };

        struct AudioStubState
        {
            bool initialized = false;
            std::array<VoiceTransferState, kLibSdCoreCount> voiceTransfers{};
            std::array<BlockTransferState, kLibSdCoreCount> blockTransfers{};
        };

        std::mutex g_audio_stub_mutex;
        AudioStubState g_audio_stub_state;

        void resetAudioStubStateUnlocked()
        {
            g_audio_stub_state = {};
        }

        uint32_t currentBlockStatus(const BlockTransferState &transfer)
        {
            const uint32_t position = (transfer.base + transfer.offset) & kAudioPositionMask;
            const uint32_t halfSize = transfer.size / 2u;
            const uint32_t bank = (transfer.loop && halfSize != 0u && transfer.offset >= halfSize) ? 1u : 0u;
            return (bank << 24u) | position;
        }
    }

    void resetAudioStubState()
    {
        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        resetAudioStubStateUnlocked();
    }

    void sceSdCallBack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenSdCallBack(rdram, ctx, runtime)) // haven-local: real SDRDRV RPC
            return;
        TODO_NAMED("sceSdCallBack", rdram, ctx, runtime);
    }

    void sceSdRemote(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenSdRemote(rdram, ctx, runtime)) // haven-local: real SDRDRV RPC
            return;
        (void)runtime;

        const uint32_t cmd = getRegU32(ctx, 5);
        const uint32_t cmdArg0 = getRegU32(ctx, 6);
        const uint32_t cmdArg1 = getRegU32(ctx, 7);
        const uint32_t sp = getRegU32(ctx, 29);
        const uint32_t arg4Reg = getRegU32(ctx, 8);
        const uint32_t arg5Reg = getRegU32(ctx, 9);
        const uint32_t arg6Reg = getRegU32(ctx, 10);
        const uint32_t arg4Stk = FAST_READ32(sp + 0x10u);
        const uint32_t arg5Stk = FAST_READ32(sp + 0x14u);
        const uint32_t arg6Stk = FAST_READ32(sp + 0x18u);
        const uint32_t arg4 = (arg4Reg != 0u) ? arg4Reg : arg4Stk;
        const uint32_t arg5 = (arg5Reg != 0u) ? arg5Reg : arg5Stk;
        const uint32_t arg6 = (arg6Reg != 0u) ? arg6Reg : arg6Stk;

        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        g_audio_stub_state.initialized = true;
        const uint32_t core = cmdArg0 & (kLibSdCoreCount - 1u);
        VoiceTransferState &voiceTransfer = g_audio_stub_state.voiceTransfers[core];
        BlockTransferState &blockTransfer = g_audio_stub_state.blockTransfers[core];
        uint32_t returnValue = 0u;

        if (cmd == kLibSdCmdVoiceTrans)
        {
            voiceTransfer.sourceAddress = arg4;
            voiceTransfer.destinationAddress = arg5;
            voiceTransfer.size = arg6;
            voiceTransfer.mode = static_cast<uint16_t>(cmdArg1);
            voiceTransfer.completed = true;

            // sceSdVoiceTrans returns the transferred byte count for DMA
            // mode and zero for its synchronous programmed-I/O mode.
            returnValue = ((voiceTransfer.mode & kLibSdTransModeIo) != 0u)
                              ? 0u
                              : voiceTransfer.size;

            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[Audio:VoiceTrans] core=" << core
                          << " src=0x" << std::hex << voiceTransfer.sourceAddress
                          << " dest=0x" << voiceTransfer.destinationAddress
                          << " size=0x" << voiceTransfer.size
                          << " mode=0x" << voiceTransfer.mode
                          << std::dec << std::endl;
            });
        }
        else if (cmd == kLibSdCmdBlockTrans)
        {
            const uint32_t direction = cmdArg1 & kLibSdTransDirectionMask;
            if (direction == kLibSdTransStop)
            {
                returnValue = currentBlockStatus(blockTransfer);
                blockTransfer = {};
            }
            else if (arg4 != 0u && arg5 != 0u)
            {
                blockTransfer.base = arg4 & kAudioPositionMask;
                blockTransfer.size = arg5;
                blockTransfer.pauseBase =
                    ((arg6 != 0u) ? arg6 : arg4) & kAudioPositionMask;
                blockTransfer.mode = static_cast<uint16_t>(cmdArg1);
                blockTransfer.loop = (cmdArg1 & kLibSdTransLoop) != 0u;

                const uint32_t pauseOffset =
                    (blockTransfer.pauseBase - blockTransfer.base) & kAudioPositionMask;
                blockTransfer.offset = (pauseOffset < blockTransfer.size) ? pauseOffset : 0u;
                blockTransfer.statusTraceCount = 0u;
                blockTransfer.active = true;
                returnValue = 0u;
            }
            else
            {
                returnValue = std::numeric_limits<uint32_t>::max();
            }

            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[Audio:BlockTrans] core=" << core
                          << " active=" << blockTransfer.active
                          << " base=0x" << std::hex << blockTransfer.base
                          << " size=0x" << blockTransfer.size
                          << " pause=0x" << blockTransfer.pauseBase
                          << " offset=0x" << blockTransfer.offset
                          << std::dec << std::endl;
            });
        }
        else if (cmd == kLibSdCmdVoiceTransStatus)
        {
            returnValue = voiceTransfer.completed ? 1u : 0u;
        }
        else if (cmd == kLibSdCmdBlockTransStatus)
        {
            if (blockTransfer.active && blockTransfer.size != 0u)
            {
                blockTransfer.offset = (blockTransfer.offset + kAudioTransferUnit) % blockTransfer.size;
                if (blockTransfer.statusTraceCount < 32u)
                {
                    PS2_IF_AGRESSIVE_LOGS({
                        std::cerr << "[Audio:BlockStatus] core=" << core
                                  << " status=0x" << std::hex << currentBlockStatus(blockTransfer)
                                  << " offset=0x" << blockTransfer.offset
                                  << " size=0x" << blockTransfer.size
                                  << std::dec << std::endl;
                    });
                    ++blockTransfer.statusTraceCount;
                }
            }
            returnValue = currentBlockStatus(blockTransfer);
        }
        else if (cmd == kLibSdCmdSetParam)
        {
            (void)cmdArg0;
            (void)cmdArg1;
            returnValue = 0u;
        }

        setReturnU32(ctx, returnValue);
    }

    void sceSdRemoteInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenSdRemoteInit(rdram, ctx, runtime)) // haven-local: real SDRDRV RPC
            return;
        (void)rdram;
        (void)runtime;

        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        resetAudioStubStateUnlocked();
        g_audio_stub_state.initialized = true;
        setReturnS32(ctx, 0);
    }

    void sceSdTransToIOP(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (havenSdTransToIOP(rdram, ctx, runtime)) // haven-local: real SDRDRV RPC
            return;
        TODO_NAMED("sceSdTransToIOP", rdram, ctx, runtime);
    }

    void sceSSyn_BreakAtick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_BreakAtick", rdram, ctx, runtime);
    }

    void sceSSyn_ClearBreakAtick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_ClearBreakAtick", rdram, ctx, runtime);
    }

    void sceSSyn_SendExcMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendExcMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendNrpnMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendNrpnMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendRpnMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendRpnMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendShortMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendShortMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SetChPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetChPriority", rdram, ctx, runtime);
    }

    void sceSSyn_SetMasterVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetMasterVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutPortVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetOutPortVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutputAssign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetOutputAssign", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutputMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSSyn_SetPortMaxPoly(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetPortMaxPoly", rdram, ctx, runtime);
    }

    void sceSSyn_SetPortVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetPortVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetTvaEnvMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetTvaEnvMode", rdram, ctx, runtime);
    }

    void sceSynthesizerAmpProcI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAmpProcI", rdram, ctx, runtime);
    }

    void sceSynthesizerAmpProcNI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAmpProcNI", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignAllNoteOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignAllNoteOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignAllSoundOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignAllSoundOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignHoldChange(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignHoldChange", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignNoteOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignNoteOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignNoteOn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignNoteOn", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcPortamentPitch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcPortamentPitch", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcTvfCoefAll(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcTvfCoefAll", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcTvfCoefF0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcTvfCoefF0", rdram, ctx, runtime);
    }

    void sceSynthesizerCent2PhaseInc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCent2PhaseInc", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeEffectSend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeEffectSend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeHsPanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeHsPanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnCutOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnCutOff", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnLfoDepth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnLfoDepth", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnLfoRate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnLfoRate", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeOutAttrib(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeOutAttrib", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeOutVol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeOutVol", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartBendSens(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartBendSens", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartExpression(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartExpression", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartHsExpression(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartHsExpression", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartHsPitchBend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartHsPitchBend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartModuration(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartModuration", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartPitchBend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartPitchBend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartVolume", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePortamento(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePortamento", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePortamentoTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePortamentoTime", rdram, ctx, runtime);
    }

    void sceSynthesizerClearKeyMap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerClearKeyMap", rdram, ctx, runtime);
    }

    void sceSynthesizerClearSpr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerClearSpr", rdram, ctx, runtime);
    }

    void sceSynthesizerCopyOutput(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCopyOutput", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaFromSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaFromSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaSpr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaSpr", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaToSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaToSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerGetPartial(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetPartial", rdram, ctx, runtime);
    }

    void sceSynthesizerGetPartOutLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetPartOutLevel", rdram, ctx, runtime);
    }

    void sceSynthesizerGetSampleParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetSampleParam", rdram, ctx, runtime);
    }

    void sceSynthesizerHsMessage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerHsMessage", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoNone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoNone", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoProc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoProc", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSawDown(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSawDown", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSawUp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSawUp", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSquare(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSquare", rdram, ctx, runtime);
    }

    void sceSynthesizerReadNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadNoise", rdram, ctx, runtime);
    }

    void sceSynthesizerReadNoiseAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadNoiseAdd", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample16(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample16", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample16Add(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample16Add", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample8", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample8Add(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample8Add", rdram, ctx, runtime);
    }

    void sceSynthesizerResetPart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerResetPart", rdram, ctx, runtime);
    }

    void sceSynthesizerRestorDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerRestorDma", rdram, ctx, runtime);
    }

    void sceSynthesizerSelectPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSelectPatch", rdram, ctx, runtime);
    }

    void sceSynthesizerSendShortMessage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSendShortMessage", rdram, ctx, runtime);
    }

    void sceSynthesizerSetMasterVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetMasterVolume", rdram, ctx, runtime);
    }

    void sceSynthesizerSetRVoice(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetRVoice", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupDma", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupLfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupLfo", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupMidiModuration(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupMidiModuration", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupMidiPanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupMidiPanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupNewNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupNewNoise", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupReleaseEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupReleaseEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetuptEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetuptEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupTruncateTvaEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupTruncateTvaEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupTruncateTvfPitchEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupTruncateTvfPitchEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerTonegenerator(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTonegenerator", rdram, ctx, runtime);
    }

    void sceSynthesizerTransposeMatrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTransposeMatrix", rdram, ctx, runtime);
    }

    void sceSynthesizerTvfProcI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTvfProcI", rdram, ctx, runtime);
    }

    void sceSynthesizerTvfProcNI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTvfProcNI", rdram, ctx, runtime);
    }

    void sceSynthesizerWaitDmaFromSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerWaitDmaFromSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerWaitDmaToSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerWaitDmaToSPR", rdram, ctx, runtime);
    }

    void sceSynthsizerGetDrumPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerGetDrumPatch", rdram, ctx, runtime);
    }

    void sceSynthsizerGetMeloPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerGetMeloPatch", rdram, ctx, runtime);
    }

    void sceSynthsizerLfoNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerLfoNoise", rdram, ctx, runtime);
    }

    void sceSynthSizerLfoTriangle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthSizerLfoTriangle", rdram, ctx, runtime);
    }
}
