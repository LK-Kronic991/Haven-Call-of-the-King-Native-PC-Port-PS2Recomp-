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
