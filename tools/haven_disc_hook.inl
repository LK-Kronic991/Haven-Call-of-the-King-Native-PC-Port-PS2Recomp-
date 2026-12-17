// haven-local (patch 35): Native PC hooks for Haven's NuSoundF* file-reader API (#10).
//
// Haven routes almost all game asset reads (RWLDS.DAT, DLL.DAT, FERRA/TEX*.RW3,
// INTRO_30.PSS, VID_NTSC.PSS, CUBE.BIN, SYSTEM.RW3, MKSPACE.DAT, ...) through
// NuSoundFOpen / NuSoundFRead / NuSoundFSeek / NuSoundFClose / NuSoundFOpenSize,
// which originally sent SIF RPCs to NUSOUND2.IRX on the IOP, busy-spun for 60,000
// iterations per open, traversed a synthesized virtual ISO9660 directory, and DMA'd
// 2048-byte sectors back to EE RAM.
//
// With these hooks (active by default; set PS2X_NATIVE_DISC=0 to fall back to the
// original recompiled NuSoundF* functions + IOP NUSOUND2.IRX path), all EE file I/O
// goes straight to native PC files under extracted/ with zero IOP overhead while
// keeping the guest 0x652DD0 slot table 100% consistent.

#include "ps2_runtime_macros.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

void NuSoundFOpen_0x20cd60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuSoundFRead_0x20d0c8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuSoundFClose_0x20dfd8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuSoundFSeek_0x20e048(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuSoundFOpenSize_0x20e138(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

extern "C"
{
    bool havenNativeDiscEnabled();
    void havenNativeDiscInit();
    bool havenNativeDiscResolvePathC(const char *rootHintUtf8,
                                     const char *ps2Path,
                                     char *hostPathBuf,
                                     size_t hostPathBufSize,
                                     uint64_t *sizeBytesOut,
                                     uint32_t *baseLbnOut,
                                     uint32_t *sectorsOut,
                                     uint32_t *entryIdxOut);
    bool havenNativeDiscReadEntry(uint32_t entryIdx,
                                  uint64_t offsetBytes,
                                  uint8_t *dst,
                                  size_t byteCount,
                                  bool zeroPadTail,
                                  size_t *actualReadOut);
    void havenNativeDiscRecordNuSoundOpen();
    void havenNativeDiscRecordNuSoundRead();
}

namespace
{
    constexpr uint32_t kNuSoundFileTableBase = 0x00652DD0u;
    constexpr uint32_t kNuSoundFileSlotStride = 0x110u;
    constexpr uint32_t kNuSoundFileSlotCount = 16u;
    constexpr uint32_t kNuSoundFileFdBase = 17u; // 0x11
    constexpr uint32_t kNuSoundCacheActiveFdAddr = 0x004F5A30u;

    struct NativeNuSoundSlot
    {
        bool open = false;
        uint32_t entryIdx = UINT32_MAX;
        uint64_t sizeBytes = 0u;
    };

    std::mutex g_havenNuSoundDiscMutex;
    std::array<NativeNuSoundSlot, kNuSoundFileSlotCount> g_havenNuSoundSlots{};

    inline uint32_t havenDiscRd32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0;
        std::memcpy(&v, rdram + (addr & PS2_RAM_MASK), sizeof(v));
        return v;
    }

    inline void havenDiscWr32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, sizeof(v));
    }

    std::string havenDiscReadGuestCString(const uint8_t *rdram, uint32_t addr, size_t maxLen = 256u)
    {
        std::string out;
        if (addr == 0u)
            return out;
        out.reserve(64u);
        for (size_t i = 0u; i < maxLen; ++i)
        {
            const char c = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (c == '\0')
                break;
            out.push_back(c);
        }
        return out;
    }

    void havenNuSoundFOpenHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenNativeDiscEnabled())
        {
            NuSoundFOpen_0x20cd60(rdram, ctx, runtime);
            return;
        }

        const uint32_t pathAddr = GPR_U32(ctx, 4);
        const std::string guestPath = havenDiscReadGuestCString(rdram, pathAddr, 255u);

        std::lock_guard<std::mutex> lock(g_havenNuSoundDiscMutex);

        // Find free slot matching guest NuSoundFOpen (checks slot.inUse == 0).
        int freeSlot = -1;
        for (uint32_t i = 0u; i < kNuSoundFileSlotCount; ++i)
        {
            const uint32_t slotAddr = kNuSoundFileTableBase + i * kNuSoundFileSlotStride;
            if (havenDiscRd32(rdram, slotAddr + 0x00u) == 0u)
            {
                freeSlot = static_cast<int>(i);
                break;
            }
        }
        if (freeSlot < 0)
        {
            SET_GPR_S32(ctx, 2, 0);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        uint64_t sizeBytes = 0u;
        uint32_t baseLbn = 0u;
        uint32_t sectors = 0u;
        uint32_t entryIdx = UINT32_MAX;
        const std::string rootHint = PS2Runtime::getIoPaths().cdRoot.string();
        const bool found = havenNativeDiscResolvePathC(
            rootHint.c_str(), guestPath.c_str(),
            nullptr, 0u,
            &sizeBytes, &baseLbn, &sectors, &entryIdx);

        // Match Haven's NuSoundFOpen exact contract: missing file OR 0-byte file
        // (such as DATA/BIN/FERRA/TEX008.RW3 and TEX016.RW3) returns -1 and leaves slot free.
        if (!found || sizeBytes == 0u)
        {
            if (std::getenv("PS2X_CD_TRACE") != nullptr)
                std::fprintf(stderr, "[haven-disc] NuSoundFOpen(\"%s\") -> -1 (%s)\n",
                             guestPath.c_str(), found ? "0-byte file" : "not found");
            SET_GPR_S32(ctx, 2, -1);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        const uint32_t slotAddr = kNuSoundFileTableBase + static_cast<uint32_t>(freeSlot) * kNuSoundFileSlotStride;
        const uint32_t size32 = static_cast<uint32_t>(std::min<uint64_t>(sizeBytes, 0xFFFFFFFFull));
        havenDiscWr32(rdram, slotAddr + 0x00u, 1u);
        havenDiscWr32(rdram, slotAddr + 0x04u, baseLbn);
        havenDiscWr32(rdram, slotAddr + 0x08u, size32);
        havenDiscWr32(rdram, slotAddr + 0x0Cu, 0u);

        // Store path in slot + 0x10 (up to 255 bytes + NUL).
        const size_t copyLen = std::min<size_t>(guestPath.size(), 255u);
        uint8_t *nameDst = rdram + ((slotAddr + 0x10u) & PS2_RAM_MASK);
        if (copyLen > 0u)
            std::memcpy(nameDst, guestPath.data(), copyLen);
        nameDst[copyLen] = 0u;

        g_havenNuSoundSlots[static_cast<size_t>(freeSlot)] = NativeNuSoundSlot{true, entryIdx, sizeBytes};
        havenNativeDiscRecordNuSoundOpen();

        const int32_t fd = static_cast<int32_t>(kNuSoundFileFdBase + static_cast<uint32_t>(freeSlot));
        if (std::getenv("PS2X_CD_TRACE") != nullptr)
            std::fprintf(stderr, "[haven-disc] NuSoundFOpen(\"%s\") -> fd=%d size=%llu\n",
                         guestPath.c_str(), fd, static_cast<unsigned long long>(sizeBytes));

        SET_GPR_S32(ctx, 2, fd);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenNuSoundFReadHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenNativeDiscEnabled())
        {
            NuSoundFRead_0x20d0c8(rdram, ctx, runtime);
            return;
        }

        const int32_t fd = GPR_S32(ctx, 4);
        const uint32_t dstAddr = GPR_U32(ctx, 5);
        const uint32_t reqBytes = GPR_U32(ctx, 6);

        const int32_t slotIdx = fd - static_cast<int32_t>(kNuSoundFileFdBase);
        if (slotIdx < 0 || slotIdx >= static_cast<int32_t>(kNuSoundFileSlotCount) || reqBytes == 0u)
        {
            SET_GPR_S32(ctx, 2, 0);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        uint32_t entryIdx = UINT32_MAX;
        uint32_t slotAddr = kNuSoundFileTableBase + static_cast<uint32_t>(slotIdx) * kNuSoundFileSlotStride;
        uint32_t curPos = 0u;
        uint32_t fileSize = 0u;
        {
            std::lock_guard<std::mutex> lock(g_havenNuSoundDiscMutex);
            const NativeNuSoundSlot &s = g_havenNuSoundSlots[static_cast<size_t>(slotIdx)];
            if (!s.open || havenDiscRd32(rdram, slotAddr + 0x00u) == 0u)
            {
                SET_GPR_S32(ctx, 2, 0);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            entryIdx = s.entryIdx;
            fileSize = havenDiscRd32(rdram, slotAddr + 0x08u);
            curPos = havenDiscRd32(rdram, slotAddr + 0x0Cu);
        }

        if (curPos >= fileSize)
        {
            SET_GPR_S32(ctx, 2, 0);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        const uint32_t remaining = fileSize - curPos;
        uint32_t toRead = std::min<uint32_t>(reqBytes, remaining);
        const uint32_t dstOffset = dstAddr & PS2_RAM_MASK;
        if (dstOffset >= PS2_RAM_SIZE)
        {
            SET_GPR_S32(ctx, 2, 0);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        const uint32_t maxRamBytes = PS2_RAM_SIZE - dstOffset;
        if (toRead > maxRamBytes)
            toRead = maxRamBytes;

        size_t actualRead = 0u;
        const bool ok = havenNativeDiscReadEntry(entryIdx, curPos, rdram + dstOffset, toRead, false, &actualRead);
        if (!ok)
        {
            std::fprintf(stderr, "[haven-disc] NuSoundFRead FAILED fd=%d pos=%u len=%u\n", fd, curPos, toRead);
            SET_GPR_S32(ctx, 2, 0);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        const uint32_t read32 = static_cast<uint32_t>(actualRead);
        havenDiscWr32(rdram, slotAddr + 0x0Cu, curPos + read32);
        havenNativeDiscRecordNuSoundRead();

        SET_GPR_U32(ctx, 2, read32);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenNuSoundFSeekHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenNativeDiscEnabled())
        {
            NuSoundFSeek_0x20e048(rdram, ctx, runtime);
            return;
        }

        const int32_t fd = GPR_S32(ctx, 4);
        const int32_t offset = GPR_S32(ctx, 5);
        const int32_t whence = GPR_S32(ctx, 6);

        const int32_t slotIdx = fd - static_cast<int32_t>(kNuSoundFileFdBase);
        if (slotIdx < 0 || slotIdx >= static_cast<int32_t>(kNuSoundFileSlotCount))
        {
            SET_GPR_S32(ctx, 2, -1);
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }

        const uint32_t slotAddr = kNuSoundFileTableBase + static_cast<uint32_t>(slotIdx) * kNuSoundFileSlotStride;
        const uint32_t fileSize = havenDiscRd32(rdram, slotAddr + 0x08u);
        const uint32_t curPos = havenDiscRd32(rdram, slotAddr + 0x0Cu);

        // Exact Haven NuSoundFSeek semantics (see NuSoundFSeek_0x20e048.cpp):
        //   whence == 0 (SEEK_SET): pos = offset
        //   whence == 1 (SEEK_CUR): pos = curPos + offset
        //   whence == 2 (SEEK_END): pos = fileSize - offset
        uint32_t newPos = curPos;
        if (whence == 1)
            newPos = static_cast<uint32_t>(static_cast<int32_t>(curPos) + offset);
        else if (whence == 2)
            newPos = static_cast<uint32_t>(static_cast<int32_t>(fileSize) - offset);
        else
            newPos = static_cast<uint32_t>(offset);

        havenDiscWr32(rdram, slotAddr + 0x0Cu, newPos);
        SET_GPR_U32(ctx, 2, newPos);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenNuSoundFCloseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenNativeDiscEnabled())
        {
            NuSoundFClose_0x20dfd8(rdram, ctx, runtime);
            return;
        }

        const int32_t fd = GPR_S32(ctx, 4);
        if (static_cast<int32_t>(havenDiscRd32(rdram, kNuSoundCacheActiveFdAddr)) == fd)
            havenDiscWr32(rdram, kNuSoundCacheActiveFdAddr, 0u);

        const int32_t slotIdx = fd - static_cast<int32_t>(kNuSoundFileFdBase);
        if (slotIdx >= 0 && slotIdx < static_cast<int32_t>(kNuSoundFileSlotCount))
        {
            std::lock_guard<std::mutex> lock(g_havenNuSoundDiscMutex);
            g_havenNuSoundSlots[static_cast<size_t>(slotIdx)] = {};
            const uint32_t slotAddr = kNuSoundFileTableBase + static_cast<uint32_t>(slotIdx) * kNuSoundFileSlotStride;
            havenDiscWr32(rdram, slotAddr + 0x00u, 0u);
        }

        SET_GPR_S32(ctx, 2, 1);
        ctx->pc = GPR_U32(ctx, 31);
    }

    void havenNuSoundFOpenSizeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!havenNativeDiscEnabled())
        {
            NuSoundFOpenSize_0x20e138(rdram, ctx, runtime);
            return;
        }

        const int32_t fd = GPR_S32(ctx, 4);
        const int32_t slotIdx = fd - static_cast<int32_t>(kNuSoundFileFdBase);
        uint32_t size = 0u;
        if (slotIdx >= 0 && slotIdx < static_cast<int32_t>(kNuSoundFileSlotCount))
        {
            const uint32_t slotAddr = kNuSoundFileTableBase + static_cast<uint32_t>(slotIdx) * kNuSoundFileSlotStride;
            size = havenDiscRd32(rdram, slotAddr + 0x08u);
        }
        SET_GPR_U32(ctx, 2, size);
        ctx->pc = GPR_U32(ctx, 31);
    }
} // namespace

static void havenInstallDiscHooks(PS2Runtime &runtime)
{
    if (!havenNativeDiscEnabled())
    {
        std::fprintf(stderr, "[haven-disc] PS2X_NATIVE_DISC=0: using emulated CDVD / IOP NUSOUND2 file path\n");
        return;
    }

    havenNativeDiscInit();
    const bool ok =
        runtime.registerFunction(0x20cd60u, havenNuSoundFOpenHook) &&
        runtime.registerFunction(0x20d0c8u, havenNuSoundFReadHook) &&
        runtime.registerFunction(0x20dfd8u, havenNuSoundFCloseHook) &&
        runtime.registerFunction(0x20e048u, havenNuSoundFSeekHook) &&
        runtime.registerFunction(0x20e138u, havenNuSoundFOpenSizeHook);

    if (!ok)
        std::fprintf(stderr, "[haven-disc] WARNING: could not install one or more NuSoundF* hooks\n");
}
