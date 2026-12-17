#!/usr/bin/env python3
"""Haven-specific local patches to ps2xRuntime/ps2xIOP. Every run starts from the pristine upstream
file (git HEAD) and only writes files whose patched content changed, so edits to a patch take effect.

1. Guest heap hard limit 0x01F00000 -> 0x01FC0000 (runtime + SetupHeap/EndOfHeap syscalls).
   Haven allocates a ~21 MB level buffer (LEVELBUFFERSIZE) and expects the heap to reach
   close to the stack, as on real hardware (~0x1FE0000). The runtime reserves the top 1 MB
   for its own stacks; 256 KB is left for them instead.
2. Guest printf always logs (upstream only logs with PS2X_ENABLE_AGRESSIVE_LOGS, which we
   keep off for speed). Engine errors (NuErrorFunction) then show up in the log.

13. 64MB guest RAM, game still sees 32MB.
14. DLL.DAT hook (tools/haven_dll_hook.inl + work/dll/haven_dll_table.h).
15. VU1 host-time line in the PS2X_PERF_LOG report.
16. VU1 cycle budget 65536 -> 2M (sky renderer needs ~94k).
17. Fast VU1 engine (tools/haven_vu1_fast.inl); PS2X_VU1_REFERENCE=1 = old engine.
18. [haven-gswait] lines: where the game thread waits for the GS thread.
19. F9 = record 20 frames of GS commands to gs_record_N.bin (tools/haven_gs_record.inl).
20. GPU renderer for the GS (tools/gpu/), on with PS2X_GS_GPU=1 (run_game_gpu.bat).
21. VU JR/JALR read the jump register's new value (no branch backup) - fixes missing planets/sky.
22. libm sin/cos/sqrt/pow/floor/fabs use Haven's double (soft-float, 64-bit GPR) calling convention.
27. GIF packets parsed on a worker thread (tools/haven_gif_thread.inl), PS2X_GIF_THREAD=0 = off.
26. MMI instructions lane by lane (tools/haven_mmi.inl, recompiler side: tools/patch_recompiler.py).
28. VIF1 + VU1 on a worker thread (tools/haven_vu1_thread.inl), PS2X_VU1_THREAD=0 = off.
31. PSS cutscenes: sceSdRemote through SDRDRV.IRX on the IOP (movie sound), RotateThreadReadyQueue EE time
    (movie speed), O(1) PSS demux erase, [haven-fmv] perf line.
32. IOP cycles spent inside RPC handlers are charged to the EE and repaid by the IOP (PSS movie audio ran 1.7x).
33. MPEG end-of-stream: sceMpegIsEnd returns 1 after 0x000001B9 (program end) drains decodedFrames without
    requiring sceCdStRead EOF (Haven reads PSS via NuFileRead), and demux wakes waiters on streamEnded.
34. Native FMV audio (#8): demux PSS 0xBD PCM straight to a lock-free host ring mixed into fillHostAudio()
    with PTS sync and answer ezmpeg's sceSdRemote natively with zero IOP involvement (PS2X_FMV_AUDIO=iop = old IOP path).
35. VRAM-free GL targets & PC textures (#6, tools/gpu/): persistent GPU-resident ColorSurface/DepthSurface FBOs,
    direct GPU clear/present/RTT, PC-side linear texture & CLUT cache (glTexSubImage2D), deferred bufVram uploads,
    and CT24/fbmsk=0x00FFFFFF GL support (PS2X_VRAM_FREE=0 = eager bufVram fallback).
36. Native PC memory cards (#11, tools/haven_native_mc.inl): bypass IOP MCMAN.IRX/MCSERV.IRX and raw 8 MB .ps2
    card images, store saves under <game_root>/saves/mc0 (configurable via PS2X_SAVE_DIR, auto-migrating from
    extracted/mc0), fix SCE_CREAT (0x0200) write-mode & sceMcGetDir exact-entry matching, add atomic writes on
    sceMcClose and mode=1 GetDir continuation, and gate per-frame [MC] logs behind PS2X_MC_TRACE=1
    (PS2X_NATIVE_MC=0 = legacy IOP MCMAN/MCSERV fallback).

39. Native PC sound (#9, tools/haven_native_sound.inl): NUSOUND2.IRX recompiled to C++ (tools/irx_recomp.py),
    native IOP services + native SPU2 mixed in the PC audio callback; NUSOUND2/LIBSD/SDRDRV no longer on the
    emulated IOP (PS2X_NATIVE_SOUND=0 = old path).

43. VU0 VCLIP: |w| and hardware clip-bit order (near terrain plates were culled).

Usage: apply_runtime_patches.py <path to ps2xRuntime>
"""
import re, sys
from pathlib import Path

import subprocess

_cache = {}   # path -> content patched so far in this run

def rd(p):
    """Pristine upstream content from git (so patches always apply to the original file),
    with line endings matched to the working-tree file."""
    p = Path(p)
    if str(p.resolve()) in _cache:
        return _cache[str(p.resolve())]
    root = rt.parent
    rel = p.resolve().relative_to(root.resolve()).as_posix()
    try:
        blob = subprocess.run(["git", "-C", str(root), "show", "HEAD:" + rel],
                              check=True, capture_output=True).stdout.decode("utf-8")
    except Exception:
        with open(p, encoding="utf-8", newline="") as f:   # no git: fall back to disk
            return f.read()
    with open(p, encoding="utf-8", newline="") as f:
        disk = f.read()
    blob = blob.replace("\r\n", "\n")
    if "\r\n" in disk:
        blob = blob.replace("\n", "\r\n")
    return blob

def wr(p, s):
    """Write only if the content actually changed (keeps timestamps -> no needless rebuilds)."""
    _cache[str(Path(p).resolve())] = s   # flushed once per file at the end of the run

def _flush():
    written = 0
    for path, content in _cache.items():
        with open(path, encoding="utf-8", newline="") as f:
            if f.read() == content:
                continue
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(content)
        written += 1
    return written

rt = Path(sys.argv[1])
changed = []

# 1. heap limit
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
old = "constexpr uint32_t kGuestHeapHardLimit = 0x01F00000u;"
new = "constexpr uint32_t kGuestHeapHardLimit = 0x01FC0000u; // haven-local: was 0x01F00000"
if old in s:
    wr(p, s.replace(old, new)); changed.append("heap limit -> 0x01FC0000")
elif new not in s:
    sys.exit("apply_runtime_patches: kGuestHeapHardLimit line not found - upstream changed, update this script")

# 2. printf always logs
p = rt / "src/lib/Kernel/Stubs/LibC.cpp"
s = rd(p)
marker = "// haven-local: printf always logs"
if marker not in s:
    start = s.find("void printf(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)")
    if start < 0:
        sys.exit("apply_runtime_patches: printf stub not found - upstream changed, update this script")
    end = s.find("    void ", start + 10)
    body = s[start:end]
    if "PS2_IF_AGRESSIVE_LOGS({" not in body:
        sys.exit("apply_runtime_patches: printf logging block not found - upstream changed")
    # Replace the whole PS2_IF_AGRESSIVE_LOGS({ ... }); block with a self-contained one that
    # doesn't depend on globals that may only exist when aggressive logs are compiled in.
    i = body.find("PS2_IF_AGRESSIVE_LOGS({")
    j = body.find("});", body.find("PS2 printf logging suppressed", i))
    if i < 0 or j < 0:
        sys.exit("apply_runtime_patches: printf logging block not found - upstream changed")
    nl = "\r\n" if "\r\n" in body else "\n"
    pad = " " * 16
    block = ("{ " + marker + nl +
             pad + "static uint32_t s_havenPrintfCount = 0;" + nl +
             pad + "if (++s_havenPrintfCount <= 5000u)" + nl +
             pad + "{" + nl +
             pad + "    RUNTIME_LOG(\"PS2 printf: \" << sanitizeForLog(rendered));" + nl +
             pad + "    RUNTIME_LOG(std::flush);" + nl +
             pad + "}" + nl +
             " " * 12 + "}")
    body = body[:i] + block + body[j + 3:]
    wr(p, s[:start] + body + s[end:]); changed.append("printf always logs")

# 3. heap trace: log large allocations and dump the heap when an allocation fails
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
marker3 = "// haven-local: heap trace"
if marker3 not in s:
    old3 = "    ensureGuestHeapInitializedLocked();\n    return allocateGuestBlockLocked(size, alignment);\n}"
    nl = "\r\n" if "\r\n" in s else "\n"
    old3 = old3.replace("\n", nl)
    if old3 not in s:
        sys.exit("apply_runtime_patches: guestMalloc body not found - upstream changed")
    new3 = """    ensureGuestHeapInitializedLocked();
    const uint32_t havenAddr = allocateGuestBlockLocked(size, alignment); // haven-local: heap trace
    if (havenAddr == 0u || size >= 0x40000u)
    {
        std::cerr << "[haven-heap] malloc(0x" << std::hex << size << ") -> 0x" << havenAddr
                  << "  heap 0x" << m_guestHeapBase << "-0x" << m_guestHeapLimit << std::dec << std::endl;
        if (havenAddr == 0u)
        {
            uint64_t used = 0, freeBytes = 0, largestFree = 0;
            for (const auto &b : m_guestHeapBlocks)
            {
                if (b.free) { freeBytes += b.size; largestFree = std::max<uint64_t>(largestFree, b.size); }
                else used += b.size;
            }
            std::cerr << "[haven-heap] FAILED  used=0x" << std::hex << used << " free=0x" << freeBytes
                      << " largestFree=0x" << largestFree << std::dec << " blocks=" << m_guestHeapBlocks.size() << std::endl;
            for (const auto &b : m_guestHeapBlocks)
                if (b.size >= 0x10000u)
                    std::cerr << "[haven-heap]   0x" << std::hex << b.addr << " size 0x" << b.size
                              << (b.free ? " free" : " used") << std::dec << std::endl;
        }
    }
    return havenAddr;
}""".replace("\n", nl)
    s = s.replace(old3, new3, 1)
    wr(p, s); changed.append("heap trace")

# 4. SetupHeap/EndOfHeap syscalls carry their own copy of the heap ceiling - keep it in step with #1
p = rt / "src/lib/Kernel/Syscalls/System.cpp"
s = rd(p)
old4 = "static constexpr uint32_t kDefaultGuestHeapEnd = 0x01F00000u;"
new4 = "static constexpr uint32_t kDefaultGuestHeapEnd = 0x01FC0000u; // haven-local: was 0x01F00000"
if old4 in s:
    wr(p, s.replace(old4, new4)); changed.append("SetupHeap/EndOfHeap ceiling -> 0x01FC0000 (%d sites)" % s.count(old4))
elif new4 not in s:
    sys.exit("apply_runtime_patches: kDefaultGuestHeapEnd not found in System.cpp - upstream changed")

# 5. EE kernel suspends don't nest. Haven's VBlankEndFn calls iSuspendThread(loader) every vblank,
#    even when the loader is already suspended, and the main thread calls ResumeThread once per
#    frame. Upstream counts nested suspends, so after N vblanks one resume never wakes the loader
#    and the game sits on "Loading" forever. Suspending an already-suspended thread is a no-op here.
p = rt / "src/lib/Kernel/EeScheduler.cpp"
s = rd(p)
marker5 = "// haven-local: suspends don't nest"
if marker5 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    fn = s.find("int EeScheduler::suspendThread(int id, bool interruptSafe)")
    old5 = "    ++target->suspendCount;"
    k = s.find(old5, fn)
    if fn < 0 or k < 0 or k - fn > 1500:
        sys.exit("apply_runtime_patches: suspendThread not found - upstream changed")
    new5 = ("    if (target->status == EeThreadStatus::Suspended ||" + nl +
            "        target->status == EeThreadStatus::WaitingSuspended) " + marker5 + nl +
            "    {" + nl +
            "        return KE_OK;" + nl +
            "    }" + nl + old5)
    s = s[:k] + new5 + s[k + len(old5):]
    wr(p, s); changed.append("non-nesting SuspendThread")

# 6. Interlaced FRAME mode (SMODE2 INT=1, FFMD=1): each field scans out (DH+1)/2 consecutive lines,
#    so games like Haven use 640x224 buffers. Upstream reads DH+1 = 448 lines, showing the front
#    buffer plus whatever follows it in VRAM (squashed, doubled picture). Read half height and
#    line-double on present. Field mode (FFMD=0) keeps upstream behaviour.
p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
marker6 = "// haven-local: interlaced frame-mode line doubling"
if marker6 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    fn = s.find("PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)")
    anchor = "    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);"
    k = s.find(anchor, fn)
    if fn < 0 or k < 0:
        sys.exit("apply_runtime_patches: PresentFromLocalMemory layout changed - update this script")
    block = nl.join([
        "    " + marker6,
        "    const bool havenHalfHeight = smode2.interlaced && smode2.frameMode;",
        "    if (havenHalfHeight)",
        "    {",
        "        height1 = std::max<uint32_t>(1u, height1 / 2u);",
        "        height2 = std::max<uint32_t>(1u, height2 / 2u);",
        "    }",
        "    auto havenLineDouble = [&](PresentationFrame &f)",
        "    {",
        "        if (!havenHalfHeight || f.height == 0u)",
        "            return;",
        "        const uint32_t outH = std::min<uint32_t>(f.height * 2u, kHostFrameHeight);",
        "        const size_t stride = static_cast<size_t>(kHostFrameWidth) * 4u;",
        "        if (f.pixels.size() < stride * kHostFrameHeight)",
        "            f.pixels.resize(stride * kHostFrameHeight, 0u);",
        "        for (int32_t y = static_cast<int32_t>(outH) - 1; y > 0; --y)",
        "            std::memmove(f.pixels.data() + static_cast<size_t>(y) * stride,",
        "                         f.pixels.data() + static_cast<size_t>(y / 2) * stride, stride);",
        "        f.height = outH;",
        "    };",
        ""])
    s = s[:k] + block + s[k:]
    # line-double right before each alpha normalisation inside this function
    end = s.find("\n}", s.find(marker6))
    seg = s[k:end]
    call = "normalizePresentationAlpha(result.pixels, result.width, result.height);"
    n = seg.count(call)
    if n != 2:
        sys.exit("apply_runtime_patches: expected 2 present sites, found %d - update this script" % n)
    seg = seg.replace(call, "havenLineDouble(result);" + nl + "            " + call, 1)
    i2 = seg.rfind(call)
    seg = seg[:i2] + "havenLineDouble(result);" + nl + "    " + seg[i2:]
    s = s[:k] + seg + s[end:]
    wr(p, s); changed.append("interlaced frame-mode line doubling")

# 7. IOP CDVD trace: log the disc calls the game's IOP modules make (file lookups, sector reads,
#    callbacks) so a stalled load can be diagnosed. Capped at 4000 lines. Goes to stderr/run_game.log.
p = rt.parent / "ps2xIOP/src/emulator/imports/iop_cdvd.cpp"
s = rd(p)
marker7 = "// haven-local: cdvd trace"
if marker7 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    if "#include <cstdio>" not in s:
        s = s.replace("#include <algorithm>", "#include <algorithm>" + nl + "#include <cstdio>" + nl + "#include <cstdlib>", 1)
    # (a) every import call except the high-frequency polls
    anchor_a = "        bool dispatchImport(uint16_t ordinal, IopCpuState &cpu)" + nl + "        {" + nl
    if anchor_a not in s:
        sys.exit("apply_runtime_patches: cdvd dispatchImport not found - upstream changed")
    trace_a = nl.join([
        "            { " + marker7,
        "                static const bool s_cdTrace = std::getenv(\"PS2X_CD_TRACE\") != nullptr;",
        "                static uint32_t s_havenCdTrace = 0;",
        "                if (s_cdTrace && ordinal != 11u && ordinal != 13u && ordinal != 28u && ++s_havenCdTrace <= 4000u)",
        "                {",
        "                    std::string extra;",
        "                    if (ordinal == 10u)",
        "                        extra = \" name=\\\"\" + memory.readString(cpu.gpr[5], 128u) + \"\\\"\";",
        "                    std::fprintf(stderr, \"[haven-cd] ord=%u a0=0x%x a1=0x%x a2=0x%x%s\\n\",",
        "                                 static_cast<unsigned>(ordinal), cpu.gpr[4], cpu.gpr[5], cpu.gpr[6], extra.c_str());",
        "                }",
        "            }", ""])
    s = s.replace(anchor_a, anchor_a + trace_a, 1)
    # (b) file lookup result
    anchor_b = "            IsoNode *node = findVirtualIsoNode(guestPath);" + nl
    if anchor_b not in s:
        sys.exit("apply_runtime_patches: searchFile body not found - upstream changed")
    trace_b = ("            if (std::getenv(\"PS2X_CD_TRACE\") != nullptr)" + nl +
               "                std::fprintf(stderr, \"[haven-cd]   search \\\"%s\\\" -> %s lsn=0x%x size=%u\\n\", guestPath.c_str()," + nl +
               "                             node ? \"found\" : \"NOT FOUND\", node ? static_cast<unsigned>(node->lsn) : 0u, node ? static_cast<unsigned>(node->size) : 0u);" + nl)
    s = s.replace(anchor_b, anchor_b + trace_b, 1)
    # (c) read failures
    anchor_c = "            if (!read || !memory.writeRam(destination, bytes.data(), bytes.size()))" + nl
    if anchor_c not in s:
        sys.exit("apply_runtime_patches: readSectors tail not found - upstream changed")
    trace_c = ("            if (!read)" + nl +
               "                std::fprintf(stderr, \"[haven-cd]   READ FAILED lsn=0x%x sectors=%u dest=0x%x\\n\", static_cast<unsigned>(lsn), static_cast<unsigned>(sectors), static_cast<unsigned>(destination));" + nl)
    s = s.replace(anchor_c, trace_c + anchor_c, 1)
    wr(p, s); changed.append("IOP cdvd trace")

# 8. Pad trace: log arguments/results of the libpad calls Haven's NuPs2ReadPad state machine makes,
#    plus any non-idle button data from scePadRead. First 20 calls each, then every 600th.
p = rt / "src/lib/Kernel/Stubs/Pad.cpp"
s = rd(p)
marker8 = "// haven-local: pad trace"
if marker8 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    first = s.find("    void scePadEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)")
    if first < 0:
        sys.exit("apply_runtime_patches: Pad.cpp layout changed - update this script")
    struct = nl.join([
        "    struct HavenPadTrace " + marker8,
        "    {",
        "        const char *name;",
        "        R5900Context *ctx;",
        "        uint32_t count, a0, a1, a2;",
        "        HavenPadTrace(const char *n, R5900Context *c, uint32_t k)",
        "            : name(n), ctx(c), count(k), a0(getRegU32(c, 4)), a1(getRegU32(c, 5)), a2(getRegU32(c, 6)) {}",
        "        ~HavenPadTrace()",
        "        {",
        "            if (count <= 20u || (count % 600u) == 0u)",
        "                std::fprintf(stderr, \"[haven-pad] %s#%u(0x%x,0x%x,0x%x) -> %d\\n\", name, count, a0, a1, a2,",
        "                             static_cast<int32_t>(getRegU32(ctx, 2)));",
        "        }",
        "    };", "", ""])
    s = s[:first] + struct + s[first:]
    names = ["scePadInit", "scePadPortOpen", "scePadGetState", "scePadInfoMode", "scePadSetMainMode",
             "scePadGetReqState", "scePadInfoAct", "scePadSetActAlign", "scePadInfoPressMode",
             "scePadEnterPressMode", "scePadRead"]
    for n in names:
        sig = "    void " + n + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl
        if sig not in s:
            sys.exit("apply_runtime_patches: %s not found in Pad.cpp - update this script" % n)
        s = s.replace(sig, sig + "        static uint32_t s_havenPadCount = 0;" + nl +
                      "        HavenPadTrace havenPadTrace{\"" + n + "\", ctx, ++s_havenPadCount};" + nl, 1)
    # button data from scePadRead (only when something is pressed)
    rd_start = s.find("    void scePadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)")
    tail = "        setReturnS32(ctx, 1);" + nl + "    }"
    k = s.find(tail, rd_start)
    if k < 0:
        sys.exit("apply_runtime_patches: scePadRead tail not found - update this script")
    btn = nl.join([
        "        {",
        "            static uint32_t s_havenBtnLogs = 0;",
        "            if ((data[2] != 0xFFu || data[3] != 0xFFu) && ++s_havenBtnLogs <= 200u)",
        "                std::fprintf(stderr, \"[haven-pad] buttons port=%d data2=0x%02x data3=0x%02x\\n\", port, data[2], data[3]);",
        "        }", ""])
    s = s[:k] + btn + s[k:]
    if "#include <cstdio>" not in s:
        inc = s.find("#include")
        s = s[:inc] + "#include <cstdio>" + nl + s[inc:]
    wr(p, s); changed.append("pad trace")

# 9. DMA chain mode never updated MADR. On hardware MADR ends just past the last transferred
#    data block. Haven's VIF1 interrupt handler (idmacVif1) reads the byte at MADR-0xD to decide
#    whether to restart a chain split by a mid-chain IRQ tag; with a stale MADR it skips the
#    restart, the VU1 busy flag never clears and the game hangs in VU1_DmaWrite.
p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
marker9 = "// haven-local: chain MADR"
if marker9 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    a1 = "                    bool stalled = false;" + nl
    a2 = ("                        if (hasPayload)" + nl +
          "                            appendData(dataAddr, tagQwc);" + nl)
    a3 = "                    m_ioRegisters[channelBase + 0x30] = tagAddr;" + nl
    for a in (a1, a2, a3):
        if s.count(a) != 1:
            sys.exit("apply_runtime_patches: chain walker layout changed (%d matches) - update this script" % s.count(a))
    s = s.replace(a1, a1 + "                    uint32_t havenMadr = 0u; " + marker9 + nl +
                  "                    bool havenMadrValid = false;" + nl, 1)
    s = s.replace(a2, a2 + "                        havenMadr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;" + nl +
                  "                        havenMadrValid = true;" + nl, 1)
    s = s.replace(a3, "                    if (havenMadrValid)" + nl +
                  "                        m_ioRegisters[channelBase + 0x10] = havenMadr;" + nl +
                  "                    if (channelBase == 0x10009000u && (lastTagUpper & 0xFFu) == 0x18u)" + nl +
                  "                    {" + nl +
                  "                        static uint32_t s_havenMidIrq = 0;" + nl +
                  "                        if (++s_havenMidIrq <= 300u)" + nl +
                  "                            std::cerr << \"[haven-dma] vif1 mid-chain irq #\" << s_havenMidIrq << \" tags=\" << tagsProcessed" + nl +
                  "                                      << std::hex << \" madr=0x\" << havenMadr << \" tadr=0x\" << tagAddr << std::dec << std::endl;" + nl +
                  "                    }" + nl + a3, 1)
    wr(p, s); changed.append("chain-mode MADR update")

# 10. VU1 trace: log microprograms that run out of cycle budget instead of ending (E-bit), and a
#     periodic summary, plus DMA chains that hit the walker's tag limit. Diagnoses "frozen" frames
#     where VU1 programs never terminate and each MSCAL burns the full 65536-cycle budget.
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
marker10 = "// haven-local: vu1 trace"
if marker10 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    a1 = "    const uint64_t budgetEnd = m_cycle + maxCycles;" + nl
    a2 = "    if (programEnded)" + nl + "    {" + nl + "        flushPipelines();" + nl
    if s.count(a1) != 1 or s.count(a2) != 1:
        sys.exit("apply_runtime_patches: VU1 run() layout changed - update this script")
    s = s.replace(a1, a1 + "    const uint32_t havenStartPc = m_state.pc; " + marker10 + nl +
                  "    const uint64_t havenStartCycle = m_cycle;" + nl, 1)
    trace = nl.join([
        "    if (m_unit == Unit::VU1)",
        "    {",
        "        static uint64_t s_havenRuns = 0, s_havenExhausted = 0;",
        "        ++s_havenRuns;",
        "        if (!programEnded)",
        "        {",
        "            ++s_havenExhausted;",
        "            if (s_havenExhausted <= 100u)",
        "            {",
        "                uint32_t havenHdr = 0u;",
        "                const uint32_t havenHdrAddr = ((static_cast<uint32_t>(m_state.vi[13]) & 0x3FFu) + 2u) * 16u;",
        "                if (m_activeVuData && havenHdrAddr + 4u <= m_activeVuDataSize)",
        "                    std::memcpy(&havenHdr, m_activeVuData + havenHdrAddr, 4u);",
        "                std::fprintf(stderr, \"[haven-vu1] budget exhausted #%llu: start pc=0x%x stopped pc=0x%x after %llu cycles\"",
        "                             \" top=0x%x itop=0x%x vi2=%d vi3=%d vi13=%d hdrN(mem[vi13+2].x)=%u\\n\",",
        "                             static_cast<unsigned long long>(s_havenExhausted), havenStartPc, m_state.pc,",
        "                             static_cast<unsigned long long>(m_cycle - havenStartCycle),",
        "                             static_cast<unsigned>(m_state.top), static_cast<unsigned>(m_state.itop),",
        "                             m_state.vi[2], m_state.vi[3], m_state.vi[13], havenHdr);",
        "            }",
        "            if (s_havenExhausted == 3u)   // dump VU1 memory + registers once, for offline replay",
        "            {",
        "                if (FILE *f = std::fopen(\"vu1_code_dump.bin\", \"wb\")) { std::fwrite(vuCode, 1, codeSize, f); std::fclose(f); }",
        "                if (FILE *f = std::fopen(\"vu1_data_dump.bin\", \"wb\")) { std::fwrite(vuData, 1, dataSize, f); std::fclose(f); }",
        "                if (FILE *f = std::fopen(\"vu1_regs_dump.txt\", \"w\"))",
        "                {",
        "                    std::fprintf(f, \"start_pc=0x%x pc=0x%x top=0x%x itop=0x%x\\n\", havenStartPc, m_state.pc,",
        "                                 static_cast<unsigned>(m_state.top), static_cast<unsigned>(m_state.itop));",
        "                    for (int r = 0; r < 16; ++r) std::fprintf(f, \"vi%d=%d\\n\", r, m_state.vi[r]);",
        "                    for (int r = 0; r < 32; ++r)",
        "                        std::fprintf(f, \"vf%d=%a %a %a %a\\n\", r, m_state.vf[r][0], m_state.vf[r][1], m_state.vf[r][2], m_state.vf[r][3]);",
        "                    std::fclose(f);",
        "                }",
        "                std::fprintf(stderr, \"[haven-vu1] dumped VU1 code/data/registers to vu1_*_dump files\\n\");",
        "            }",
        "        }",
        "        if ((s_havenRuns % 20000u) == 0u)",
        "            std::fprintf(stderr, \"[haven-vu1] runs=%llu exhausted=%llu\\n\",",
        "                         static_cast<unsigned long long>(s_havenRuns), static_cast<unsigned long long>(s_havenExhausted));",
        "    }", ""])
    s = s.replace(a2, trace + a2, 1)
    if "#include <cstdio>" not in s:
        inc = s.find("#include")
        s = s[:inc] + "#include <cstdio>" + nl + s[inc:]
    wr(p, s); changed.append("VU1 budget trace")

p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
marker10b = "// haven-local: chain tag limit trace"
if marker10b not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    a3 = "                    if (stalled)" + nl + "                        m_stalledDrainChannel = channelBase;" + nl
    if s.count(a3) != 1:
        sys.exit("apply_runtime_patches: chain walker tail changed - update this script")
    t = nl.join([
        "                    if (tagsProcessed >= kMaxChainTags) " + marker10b,
        "                    {",
        "                        static uint32_t s_havenTagLimit = 0;",
        "                        if (++s_havenTagLimit <= 50u)",
        "                            std::cerr << \"[haven-dma] chain hit tag limit on channel 0x\" << std::hex << channelBase",
        "                                      << \" tadr=0x\" << tagAddr << std::dec << std::endl;",
        "                    }", ""])
    s = s.replace(a3, t + a3, 1)
    wr(p, s); changed.append("chain tag-limit trace")

# 11. VIF1 MPG uploads split across transfer buffers were silently DROPPED (upstream only copies
#     when the whole microprogram is in the current buffer). Haven then kept running the previous
#     VU1 renderer against data meant for the new one, which loops forever (frozen intro).
#     Copy what has arrived and continue the upload at the start of the next VIF1 buffer, as the
#     real VIF stalls mid-MPG until more data arrives.
p = rt / "src/lib/ps2_vif1_interpreter.cpp"
s = rd(p)
marker11 = "// haven-local: MPG continuation"
if marker11 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    sig = "void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)" + nl + "{" + nl + \
          "    if (sizeBytes == 0u)" + nl + "        return;" + nl + nl + "    uint32_t pos = 0;" + nl
    if s.count(sig) != 1:
        sys.exit("apply_runtime_patches: processVIF1Data prologue changed - update this script")
    statics = nl.join([
        marker11,
        "static uint32_t s_havenMpgPendingDest = 0u;",
        "static uint32_t s_havenMpgPendingBytes = 0u;",
        "static uint32_t s_havenMpgSplitLogs = 0u;", "", ""])
    resume = nl.join([
        "    if (s_havenMpgPendingBytes != 0u && m_vu1Code)",
        "    {",
        "        uint32_t take = s_havenMpgPendingBytes < (sizeBytes & ~7u) ? s_havenMpgPendingBytes : (sizeBytes & ~7u);",
        "        if (s_havenMpgPendingDest + take > PS2_VU1_CODE_SIZE)",
        "            take = (s_havenMpgPendingDest < PS2_VU1_CODE_SIZE) ? (PS2_VU1_CODE_SIZE - s_havenMpgPendingDest) : 0u;",
        "        if (take != 0u)",
        "        {",
        "            std::memcpy(m_vu1Code + s_havenMpgPendingDest, data, take);",
        "            markVU1CodeModified();",
        "        }",
        "        if (s_havenMpgSplitLogs <= 60u)",
        "            std::fprintf(stderr, \"[haven-vif] MPG continued: +%u bytes at 0x%x, %u left\\n\", take, s_havenMpgPendingDest,",
        "                         s_havenMpgPendingBytes - take);",
        "        s_havenMpgPendingDest += take;",
        "        s_havenMpgPendingBytes = (take < s_havenMpgPendingBytes) ? (s_havenMpgPendingBytes - take) : 0u;",
        "        if (take == 0u)",
        "            s_havenMpgPendingBytes = 0u;",
        "        pos = take;",
        "    }", ""])
    s = s.replace(sig, statics + sig + resume, 1)
    start = s.find(sig)
    old = ("                if (pos + copyBytes <= sizeBytes)" + nl +
           "                {" + nl +
           "                    std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);" + nl +
           "                    markVU1CodeModified();" + nl +
           "                }" + nl)
    k = s.find(old, start)
    if k < 0:
        sys.exit("apply_runtime_patches: VIF1 MPG copy not found - update this script")
    new = nl.join([
        "                const uint32_t havenAvail = (pos < sizeBytes) ? ((sizeBytes - pos) < copyBytes ? (sizeBytes - pos) & ~7u : copyBytes) : 0u;",
        "                if (havenAvail != 0u)",
        "                {",
        "                    std::memcpy(m_vu1Code + destAddr, data + pos, havenAvail);",
        "                    markVU1CodeModified();",
        "                }",
        "                {",
        "                    static uint32_t s_havenMpgLogs = 0u;",
        "                    if (destAddr == 0x1800u && ++s_havenMpgLogs <= 40u)",
        "                    {",
        "                        uint32_t w0 = 0u, w1 = 0u;",
        "                        if (havenAvail >= 0x108u) { std::memcpy(&w0, data + pos + 0x100u, 4u); std::memcpy(&w1, data + pos + 0x104u, 4u); }",
        "                        std::fprintf(stderr, \"[haven-vif] MPG to 0x1800: %u instructions (pair@0x1900 %08x %08x)\\n\", instructionCount, w0, w1);",
        "                    }",
        "                }",
        "                if (havenAvail < copyBytes)",
        "                {",
        "                    s_havenMpgPendingDest = destAddr + havenAvail;",
        "                    s_havenMpgPendingBytes = copyBytes - havenAvail;",
        "                    if (++s_havenMpgSplitLogs <= 60u)",
        "                        std::fprintf(stderr, \"[haven-vif] MPG split: dest=0x%x total=%u bytes, %u in this buffer\\n\",",
        "                                     destAddr, copyBytes, havenAvail);",
        "                }", ""])
    s = s[:k] + new + s[k + len(old):]
    if "#include <cstdio>" not in s:
        s = s.replace("#include <cstring>", "#include <cstring>" + nl + "#include <cstdio>", 1)
    wr(p, s); changed.append("VIF1 MPG continuation")

# 12. VU1 branch hazard for LSU address increments. Real hardware: a conditional branch reading a
#     VI register that was post-incremented / pre-decremented by TWO CONSECUTIVE LQI/LQD/SQI/SQD
#     instructions of that same register immediately before the branch sees the value from before
#     both increments (a single LSU increment or IALU write keeps upstream's one-instruction rule,
#     so "LQI vi3; SQ; IBNE vi3, vi2" at 0x1830 sees the updated vi3 and terminates).
#     Haven's renderer at VU1 0x1800 (game.elf 0x5A15BC) loops on "LQI; LQI; IBNE vi3, vi2" and
#     only terminates for its N = 3*k packets with this timing; upstream's one-deep rule makes it
#     run forever (frozen intro). Kept in file-static state per VU unit so ps2_vu1.h (and the
#     whole game) doesn't need rebuilding.
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
marker12 = "// haven-local: 2-deep LSU branch backup"
if marker12 not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    rbv = ("int32_t VU1Interpreter::readBranchVi(uint8_t reg) const" + nl + "{" + nl +
           "    if (reg == 0u)" + nl + "        return 0;" + nl)
    a_clear = "        m_viBranchBackupValid = false;" + nl + nl + "        if (hasUpperWrite)" + nl
    a_rec = ("        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)" + nl +
             "            recordViWriteForBranch(writtenVi, oldVi);" + nl)
    a_reset = "    m_viBranchBackupValid = false;" + nl + "    m_stopRequested = false;" + nl
    for a in (rbv, a_clear, a_rec, a_reset):
        if s.count(a) != 1:
            sys.exit("apply_runtime_patches: VU1 branch backup layout changed (%d) - update this script" % s.count(a))
    helpers = nl.join([
        marker12,
        "namespace",
        "{",
        "    struct HavenLsuBranchBackup",
        "    {",
        "        bool valid = false;   // backup recorded by the previous pair was an LSU increment",
        "        bool olderValid = false;",
        "        uint8_t olderReg = 0;",
        "        int32_t olderValue = 0;",
        "    };",
        "    HavenLsuBranchBackup g_havenLsuBackup[2]; // [0]=VU0, [1]=VU1",
        "    inline bool havenIsLsuIncrement(uint32_t lower)",
        "    {",
        "        if ((lower >> 25) != 0x40u)",
        "            return false;",
        "        const uint32_t special = (lower & 3u) | ((lower >> 4) & 0x7Cu);",
        "        return special >= 0x34u && special <= 0x37u; // LQI, SQI, LQD, SQD",
        "    }",
        "}", "", ""])
    inc = "#include <ps2_log.h>" + nl
    if s.count(inc) != 1:
        sys.exit("apply_runtime_patches: VU1 core include block changed - update this script")
    s = s.replace(inc, inc + nl + helpers, 1)
    s = s.replace(rbv, rbv +
        "    {" + nl +
        "        const HavenLsuBranchBackup &h = g_havenLsuBackup[m_unit == Unit::VU1 ? 1 : 0];" + nl +
        "        if (h.olderValid && h.olderReg == reg &&" + nl +
        "            h.valid && m_viBranchBackupValid && m_viBranchBackupReg == reg)" + nl +
        "            return h.olderValue;" + nl +
        "    }" + nl, 1)
    s = s.replace(a_clear,
        "        {" + nl +
        "            HavenLsuBranchBackup &h = g_havenLsuBackup[m_unit == Unit::VU1 ? 1 : 0];" + nl +
        "            h.olderValid = m_viBranchBackupValid && h.valid;" + nl +
        "            h.olderReg = m_viBranchBackupReg;" + nl +
        "            h.olderValue = m_viBranchBackupValue;" + nl +
        "            h.valid = false;" + nl +
        "        }" + nl + a_clear, 1)
    s = s.replace(a_rec, a_rec +
        "        if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead && havenIsLsuIncrement(decoded.lower))" + nl +
        "            g_havenLsuBackup[m_unit == Unit::VU1 ? 1 : 0].valid = true;" + nl, 1)
    s = s.replace(a_reset, a_reset + "    g_havenLsuBackup[m_unit == Unit::VU1 ? 1 : 0] = {};" + nl, 1)
    wr(p, s); changed.append("2-deep LSU branch backup")


# 13. 64MB of guest RAM so DLL.DAT level modules get fixed homes at 0x02000000+
#     (see tools/dll_link.py). Everything the game can see (stacks, GetMemorySize, the
#     callback stacks) stays inside the real 32MB.
p = rt / "include/runtime/ps2_memory.h"
s = rd(p)
old = "constexpr uint32_t PS2_RAM_SIZE = 32u * 1024u * 1024u; // 32MB"
if old not in s:
    sys.exit("apply_runtime_patches: PS2_RAM_SIZE line not found - upstream changed, update this script")
nl = "\r\n" if "\r\n" in s else "\n"
s = s.replace(old, "constexpr uint32_t PS2_RAM_SIZE = 64u * 1024u * 1024u; // haven-local: was 32MB (DLL homes above 32MB)" + nl +
              "constexpr uint32_t kHavenGuestRamTop = 0x02000000u;    // haven-local: what the game sees as the top of RAM", 1)
wr(p, s)

p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
for old, new, cnt in [
        ("m_asyncCallbackStackTop = PS2_RAM_SIZE;", "m_asyncCallbackStackTop = kHavenGuestRamTop;", 2),
        ("static_cast<int64_t>(PS2_RAM_SIZE - 0x10u)", "static_cast<int64_t>(kHavenGuestRamTop - 0x10u)", 1)]:
    if s.count(old) != cnt:
        sys.exit("apply_runtime_patches: '%s' expected %d times in ps2_runtime.cpp - update this script" % (old, cnt))
    s = s.replace(old, new)
wr(p, s)

p = rt / "src/lib/Kernel/Syscalls/System.cpp"
s = rd(p)
if s.count("PS2_RAM_SIZE") < 5:
    sys.exit("apply_runtime_patches: System.cpp RAM size uses changed - update this script")
wr(p, s.replace("PS2_RAM_SIZE", "kHavenGuestRamTop"))
changed.append("64MB guest RAM (game sees 32MB)")

# 14. DLL.DAT hook: copy each level module to its fixed home before the game relocates it.
tools = Path(__file__).resolve().parent
table = tools.parent / "work/dll/haven_dll_table.h"
if not table.exists():
    sys.exit("apply_runtime_patches: work/dll/haven_dll_table.h missing - run recompile.bat first")
def put(dst, content):
    if dst.exists() and dst.read_bytes() == content:
        return
    dst.write_bytes(content)
put(rt / "include/haven_dll_table.h", table.read_bytes())
put(rt / "src/haven_dll_hook.inl", (tools / "haven_dll_hook.inl").read_bytes())
put(rt / "src/haven_native_pc_menu.inl", (tools / "haven_native_pc_menu.inl").read_bytes())
put(rt / "src/haven_view_distance_hooks.inl", (tools / "haven_view_distance_hooks.inl").read_bytes())
put(rt / "src/haven_exact_save.inl", (tools / "haven_exact_save.inl").read_bytes()) # haven-local: exact-spot saves
put(rt / "src/haven_widescreen.inl", (tools / "haven_widescreen.inl").read_bytes()) # haven-local (Item #15)
p = rt / "src/main.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
inc = '#include "ps2_runtime.h"'
call = "        runtime.run();"
if s.count(inc) != 1 or s.count(call) != 1:
    sys.exit("apply_runtime_patches: main.cpp layout changed - update this script")
s = s.replace(inc, inc + nl + '#include "haven_dll_hook.inl" // haven-local', 1)
s = s.replace(call, "        havenInstallDllHook(runtime); // haven-local" + nl + call, 1)
wr(p, s)
changed.append("DLL.DAT hook")


# 15. VU1 time in the PS2X_PERF_LOG report: how much host time the VU1 interpreter takes.
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
fn = "void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,"
body = "    m_activeMemory = memory;" + nl
if s.count(fn) != 1 or s.count(body) < 1:
    sys.exit("apply_runtime_patches: VU1Interpreter::run layout changed - update this script")
timer = nl.join([
    "// haven-local: VU1 host-time accounting, printed every 5 s when PS2X_PERF_LOG is set",
    "#include <chrono>",
    "#include <atomic>",
    "namespace",
    "{",
    "    struct HavenVu1Timer",
    "    {",
    "        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();",
    "        ~HavenVu1Timer()",
    "        {",
    "            static const bool on = std::getenv(\"PS2X_PERF_LOG\") != nullptr;",
    "            if (!on)",
    "                return;",
    "            static std::atomic<uint64_t> ns{0}, runs{0};",
    "            static std::atomic<int64_t> last{0};",
    "            const auto now = std::chrono::steady_clock::now();",
    "            ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count());",
    "            ++runs;",
    "            const int64_t nowS = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();",
    "            int64_t prev = last.load();",
    "            if (prev == 0) { last.compare_exchange_strong(prev, nowS); return; }",
    "            if (nowS - prev >= 5 && last.compare_exchange_strong(prev, nowS))",
    "            {",
    "                const double busy = static_cast<double>(ns.exchange(0)) / 1e9 / static_cast<double>(nowS - prev);",
    "                std::fprintf(stderr, \"[haven-perf] vu1 busy=%.0f%% of one core, %.0f runs/s\\n\",",
    "                             busy * 100.0, static_cast<double>(runs.exchange(0)) / static_cast<double>(nowS - prev));",
    "            }",
    "        }",
    "    };",
    "}", "", ""])
s = s.replace(fn, timer + fn, 1)
i = s.index(fn)
j = s.index(body, i)
s = s[:j + len(body)] + "    HavenVu1Timer havenVu1Timer; // haven-local" + nl + s[j + len(body):]
wr(p, s)
changed.append("VU1 perf timer")


# 16. VU1 cycle budget per microprogram run 65536 -> 2,000,000. Haven's sky/planet renderer
#     subdivides each patch 4 levels deep (256 quads) and needs ~94,000 cycles; with the old
#     budget it was cut off after ~177 of 256 quads (the "budget exhausted" lines). Real VU1 runs
#     ~5 million cycles per frame, so 2M still stops a genuine runaway within a frame.
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
for old in ("m_gs, &m_memory, startPC, top, itop, 65536);", "m_gs, &m_memory, top, itop, 65536);"):
    if s.count(old) != 1:
        sys.exit("apply_runtime_patches: VU1 budget call site changed - update this script")
    s = s.replace(old, old.replace("65536);", "2000000u); // haven-local: was 65536"))
wr(p, s)
changed.append("VU1 budget 2M cycles")


# 17. Fast VU1 engine (tools/haven_vu1_fast.inl): same results cycle for cycle as the
#     reference interpreter, several times faster. PS2X_VU1_REFERENCE=1 switches back.
#     Only ps2_vu1_core.cpp changes (ps2_vu1.h is left alone, so nothing else recompiles).
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
# (a) no 64 KB memset of the XGKICK staging buffer (its bytes are always written before use)
if s.count("    m_xgkick = {};") != 2:
    sys.exit("apply_runtime_patches: m_xgkick reset sites changed - update this script")
s = s.replace("    m_xgkick = {};",
              "    m_xgkick.sourceAddress = 0; m_xgkick.totalBytes = 0; m_xgkick.copiedBytes = 0; m_xgkick.currentTagEnd = 0;" + nl +
              "    m_xgkick.cycleCredit = 0; m_xgkick.issueCycle = 0; m_xgkick.active = false; m_xgkick.currentTagEop = false; // haven-local")
# (a2) time spent handing finished XGKICK packets to the GS (shown by the PS2X_PERF_LOG profiler)
fx = "void VU1Interpreter::finishXgkick()" + nl
sub = "        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);" + nl
if s.count(fx) != 1 or s.count(sub) != 1:
    sys.exit("apply_runtime_patches: finishXgkick changed - update this script")
s = s.replace(fx, nl.join([
    "namespace // haven-local: XGKICK -> GS submission time",
    "{",
    "    struct HavenGifTime { std::atomic<uint64_t> ns{0}, bytes{0}; };",
    "    HavenGifTime &havenGifTime() { static HavenGifTime t; return t; }",
    "}", ""]) + fx, 1)
s = s.replace(sub, nl.join([
    "    {",
    "        const auto havenT0 = std::chrono::steady_clock::now(); // haven-local",
    "    " + sub.rstrip(),
    "        havenGifTime().ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - havenT0).count());",
    "        havenGifTime().bytes += m_xgkick.totalBytes;",
    "    }", ""]), 1)
s = s.replace("#include <ps2_log.h>" + nl, "#include <ps2_log.h>" + nl + "#include <atomic>" + nl + "#include <chrono>" + nl, 1)
# (b) run() hands over to the fast engine
tim = "    HavenVu1Timer havenVu1Timer; // haven-local" + nl
if s.count(tim) != 1:
    sys.exit("apply_runtime_patches: VU1 timer line missing (patch 15) - update this script")
s = s.replace(tim, tim + "    if (!havenVu1ReferenceEngine()) // haven-local: fast engine" + nl +
              "    {" + nl + "        havenRunFast(*this, vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);" + nl +
              "        return;" + nl + "    }" + nl, 1)
decl = "// haven-local: VU1 host-time accounting"
if s.count(decl) != 1:
    sys.exit("apply_runtime_patches: VU1 timer block missing - update this script")
s = s.replace(decl, nl.join([
    "namespace // haven-local: fast engine entry points (defined in haven_vu1_fast.inl)",
    "{",
    "    bool havenVu1ReferenceEngine();",
    "}",
    "void havenRunFast(VU1Interpreter &vu, uint8_t *vuCode, uint32_t codeSize, uint8_t *vuData, uint32_t dataSize,",
    "                  GS &gs, PS2Memory *memory, uint32_t maxCycles);", decl]), 1)
# (c) the engine itself, at the end of the file (it uses this file's helpers)
s = s.rstrip() + nl + nl + "#include <chrono>" + nl + "#include <memory>" + nl + "#include <mutex>" + nl + "#include <type_traits>" + nl + "#include <utility>" + nl + \
    '#include "haven_vu1_fast.inl" // haven-local' + nl
wr(p, s)
put(rt / "src/lib/vu/haven_vu1_fast.inl", (tools / "haven_vu1_fast.inl").read_bytes())
# haven-local: VU1 ahead-of-time translations (generated by tools/vucap/vu1aot from F9 captures;
# PS2X_VU1_AOT=0 turns them off). Without the file the fast engine runs everything as before.
_aot = tools / "haven_vu1_aot.inl"
if _aot.exists():
    put(rt / "src/lib/vu/haven_vu1_aot.inl", _aot.read_bytes())
elif (rt / "src/lib/vu/haven_vu1_aot.inl").exists():
    (rt / "src/lib/vu/haven_vu1_aot.inl").unlink()
# haven-local: sequential VU1 translations for timing-independent microcode (tools/vucap/vu1aot, SEQGEN;
# PS2X_VU1_SEQ=0 turns them off).
_seq = tools / "haven_vu1_seq.inl"
if _seq.exists():
    put(rt / "src/lib/vu/haven_vu1_seq.inl", _seq.read_bytes())
elif (rt / "src/lib/vu/haven_vu1_seq.inl").exists():
    (rt / "src/lib/vu/haven_vu1_seq.inl").unlink()
# Block translations (tools/haven_vu1_blk.inl, generated by tools/vucap/vu1aot_bench.cpp BLKGEN): straight runs of
# pairs with the pipeline timing worked out ahead of time. PS2X_VU1_BLK=0 = off.
# Run-time blocks (tools/haven_vu1_rtblk.inl): every VU1 program, no captures needed. PS2X_VU1_RTBLK=0 = off.
put(rt / "src/lib/vu/haven_vu1_rtblk.inl", (tools / "haven_vu1_rtblk.inl").read_bytes())
put(rt / "src/lib/vu/haven_vu1_native.inl", (tools / "haven_vu1_native.inl").read_bytes())
# Terrain renderer 000002ff082972f9 (included by haven_vu1_native.inl); the _gen part is written by
# tools/vucap/terrain_gen.py.
put(rt / "src/lib/vu/haven_vu1_terrain.inl", (tools / "haven_vu1_terrain.inl").read_bytes())
put(rt / "src/lib/vu/haven_vu1_terrain_gen.inl", (tools / "haven_vu1_terrain_gen.inl").read_bytes())
_blk = tools / "haven_vu1_blk.inl"
if _blk.exists():
    put(rt / "src/lib/vu/haven_vu1_blk.inl", _blk.read_bytes())
elif (rt / "src/lib/vu/haven_vu1_blk.inl").exists():
    (rt / "src/lib/vu/haven_vu1_blk.inl").unlink()
changed.append("fast VU1 engine")


# 18. PS2X_PERF_LOG: where the game thread waits for the GS thread (FINISH, readbacks, a full
#     command queue). Prints "[haven-gswait]" every 5 s. Timing only - behaviour unchanged.
p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
wq = "void GSCpuBackend::WaitForQueue() const" + nl
if s.count(wq) != 1:
    sys.exit("apply_runtime_patches: GSCpuBackend::WaitForQueue changed - update this script")
s = s.replace(wq, nl.join([
    "namespace // haven-local: GS wait accounting",
    "{",
    "    constexpr int kHavenGsWaitSlots = 11;",
    "    const char *const kHavenGsWaitNames[kHavenGsWaitSlots] = {",
    "        \"FINISH\", \"local-to-host\", \"presentation\", \"debug-readback\", \"reset\",",
    "        \"consume-local-to-host\", \"read-vram\", \"snapshot-vram\", \"transfer-snapshot\", \"other\", \"queue-full\"};",
    "    struct HavenGsWait",
    "    {",
    "        std::atomic<uint64_t> ns[kHavenGsWaitSlots]{};",
    "        std::atomic<uint64_t> count[kHavenGsWaitSlots]{};",
    "        std::atomic<int64_t> lastReportMs{0};",
    "    };",
    "    HavenGsWait &havenGsWait()",
    "    {",
    "        static HavenGsWait w;",
    "        return w;",
    "    }",
    "    void havenGsWaitAdd(int slot, std::chrono::steady_clock::time_point t0)",
    "    {",
    "        static const bool on = std::getenv(\"PS2X_PERF_LOG\") != nullptr;",
    "        if (!on)",
    "            return;",
    "        const auto now = std::chrono::steady_clock::now();",
    "        HavenGsWait &w = havenGsWait();",
    "        w.ns[slot] += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count());",
    "        ++w.count[slot];",
    "        const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();",
    "        int64_t last = w.lastReportMs.load();",
    "        if (last == 0) { w.lastReportMs.compare_exchange_strong(last, ms); return; }",
    "        if (ms - last < 5000 || !w.lastReportMs.compare_exchange_strong(last, ms))",
    "            return;",
    "        const double secs = (ms - last) / 1000.0;",
    "        std::string line = \"[haven-gswait] game thread waiting for GS (ms per s / waits per s):\";",
    "        for (int k = 0; k < kHavenGsWaitSlots; ++k)",
    "        {",
    "            const uint64_t n = w.count[k].exchange(0), t = w.ns[k].exchange(0);",
    "            if (n == 0)",
    "                continue;",
    "            char buf[96];",
    "            std::snprintf(buf, sizeof(buf), \" %s=%.1f/%.0f\", kHavenGsWaitNames[k], t / 1e6 / secs, n / secs);",
    "            line += buf;",
    "        }",
    "        std::fprintf(stderr, \"%s\\n\", line.c_str());",
    "    }",
    "}", "", ""]) + wq, 1)
def timed(func_sig, slot_expr):
    global s
    i = s.find(func_sig)
    if i < 0:
        sys.exit("apply_runtime_patches: %s not found - update this script" % func_sig)
    j = s.index("WaitForQueue();", i)
    s = s[:j] + "{ const auto havenT0 = std::chrono::steady_clock::now(); WaitForQueue(); havenGsWaitAdd(" + slot_expr + ", havenT0); } // haven-local" + s[j + len("WaitForQueue();"):]
timed("void GSCpuBackend::Sync(GSSyncReason reason)", "static_cast<int>(reason) < 5 ? static_cast<int>(reason) : 9")
timed("uint32_t GSCpuBackend::ConsumeLocalToHostBytes(", "5")
timed("uint32_t GSCpuBackend::ReadVram(", "6")
timed("void GSCpuBackend::SnapshotVram(", "7")
timed("GSTransferSnapshot GSCpuBackend::GetTransferSnapshot()", "8")
bp = "        m_queueProgress.wait(lock, [this]() { return m_queue.size() < kMaxQueuedCommands; });" + nl
if s.count(bp) != 1:
    sys.exit("apply_runtime_patches: GS Enqueue changed - update this script")
s = s.replace(bp, nl.join([
    "        if (m_queue.size() >= kMaxQueuedCommands) // haven-local: time a full-queue wait",
    "        {",
    "            const auto havenT0 = std::chrono::steady_clock::now();",
    "            m_queueProgress.wait(lock, [this]() { return m_queue.size() < kMaxQueuedCommands; });",
    "            havenGsWaitAdd(10, havenT0);",
    "        }", ""]), 1)
# Enqueue comes before WaitForQueue in the file: declare the helper up front
first = s.index("void GSCpuBackend::Enqueue(")
s = s[:first] + "namespace { void havenGsWaitAdd(int slot, std::chrono::steady_clock::time_point t0); } // haven-local" + nl + s[first:]
# haven-local: widen GS command queue (dense on-rail frames send ~22k commands) and avoid per-command mutex/notify contention
qcap_old = "    constexpr size_t kMaxQueuedCommands = 2048u;" + nl
if s.count(qcap_old) == 1:
    s = s.replace(qcap_old, "    constexpr size_t kMaxQueuedCommands = 32768u; // haven-local" + nl, 1)
enq_start = "void GSCpuBackend::Enqueue(Command &&command)" + nl + "{" + nl + "    {" + nl
if s.count(enq_start) == 1:
    s = s.replace(enq_start, "void GSCpuBackend::Enqueue(Command &&command)" + nl + "{" + nl + "    bool wasEmpty = false; // haven-local" + nl + "    {" + nl, 1)
enq_old = "        // Nothing was queued since the vblank, so this stream position is the vblank itself." + nl
if s.count(enq_old) == 1:
    s = s.replace(enq_old, "        wasEmpty = m_queue.empty(); // haven-local" + nl + enq_old, 1)
enq_notify_old = "        m_queue.push_back(std::move(command));" + nl + "        ++m_queueSubmitted;" + nl + "    }" + nl + "    m_queueReady.notify_one();" + nl
if s.count(enq_notify_old) == 1:
    s = s.replace(enq_notify_old,
        "        m_queue.push_back(std::move(command));" + nl +
        "        ++m_queueSubmitted;" + nl +
        "    }" + nl +
        "    if (wasEmpty) m_queueReady.notify_one(); // haven-local: notify only on empty->non-empty" + nl, 1)
rq_old = (
    "            // Readers wait on completed commands, so batches still queued would hold them up needlessly." + nl +
    "            std::lock_guard<std::mutex> lock(m_queueMutex);" + nl +
    "            ++m_queueCompleted;" + nl +
    "        }" + nl +
    "        bool idle = false;" + nl +
    "        {" + nl +
    "            std::lock_guard<std::mutex> lock(m_queueMutex);" + nl +
    "            idle = m_queue.empty();" + nl +
    "        }" + nl
)
if s.count(rq_old) == 1:
    s = s.replace(rq_old,
        "        }" + nl +
        "        bool idle = false;" + nl +
        "        {" + nl +
        "            std::lock_guard<std::mutex> lock(m_queueMutex); // haven-local: batch completion update" + nl +
        "            m_queueCompleted += work.size();" + nl +
        "            idle = m_queue.empty();" + nl +
        "        }" + nl, 1)
wr(p, s)
changed.append("GS wait accounting")


# 19. GS recorder: F9 in the game window records the next 20 frames of GS commands to gs_record_N.bin
#     (tools/haven_gs_record.inl), for testing the GPU renderer outside the game.
p = rt / "include/runtime/gs/gs_cpu_backend.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    void Execute(Command &command);" + nl
if s.count(a) != 1:
    sys.exit("apply_runtime_patches: gs_cpu_backend.h layout changed - update this script")
s = s.replace(a, a + "    void HavenRecord(const Command &command); // haven-local" + nl, 1)
wr(p, s)
p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    GSStatTimer timer(category);" + nl + "    switch (command.kind)" + nl
if s.count(a) != 1:
    sys.exit("apply_runtime_patches: GSCpuBackend::Execute changed - update this script")
s = s.replace(a, "    HavenRecord(command); // haven-local" + nl + a, 1)
s = s.rstrip() + nl + nl + '#include "haven_gs_record.inl" // haven-local' + nl
wr(p, s)
put(rt / "src/lib/gs/haven_gs_record.inl", (tools / "haven_gs_record.inl").read_bytes())
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "        if (WindowShouldClose())" + nl
if s.count(a) != 1:
    sys.exit("apply_runtime_patches: run loop changed - update this script")
s = s.replace(a, "        if (IsKeyPressed(KEY_F9)) // haven-local: record GS commands" + nl + "            havenGsRecordArm();" + nl + a, 1)
fn = "void PS2Runtime::run()" + nl
if s.count(fn) != 1:
    sys.exit("apply_runtime_patches: PS2Runtime::run changed - update this script")
s = s.replace(fn, "void havenGsRecordArm(); // haven-local (gs_cpu_backend.cpp)" + nl + nl + fn, 1)
wr(p, s)
changed.append("GS recorder (F9)")


# 20. GPU renderer (tools/gpu/): PS2X_GS_GPU=1 draws the GS on the GPU with OpenGL 4.3 compute shaders.
#     The GS thread gets its own GL context (a hidden GLFW window made on the main thread). Any failure
#     falls back to the CPU renderer.
gpu = tools / "gpu"
def glsl_header():
    out = ["// haven-local: generated by apply_runtime_patches.py from tools/gpu/*.glsl - do not edit", "#pragma once", ""]
    for name, var in (("tables.glsl", "kHavenGsTablesGlsl"), ("glsl_common.glsl", "kHavenGsCommonGlsl"),
                      ("glsl_draw.glsl", "kHavenGsDrawGlsl"), ("glsl_misc.glsl", "kHavenGsMiscGlsl")):
        text = (gpu / name).read_text(encoding="utf-8").replace("\r\n", "\n")
        # split into string pieces below the compilers' literal limits
        pieces, cur = [], ""
        for line in text.splitlines(True):
            if len(cur) + len(line) > 12000:
                pieces.append(cur); cur = ""
            cur += line
        pieces.append(cur)
        out.append("static const char " + var + "[] =")
        for piece in pieces:
            out.append('R"HAVENGLSL(' + piece + ')HAVENGLSL"')
        out.append(";")
        out.append("")
    return ("\n".join(out) + "\n").encode("utf-8")
for name in ("haven_gl.h", "haven_gs_addr.h", "haven_gs_tables.h", "haven_gs_gpu.inl", "haven_native_gl.inl", "haven_ssrt.inl"):
    put(rt / "src/lib/gs" / name, (gpu / name).read_bytes())
put(rt / "include/runtime/gs/haven_native_draw.h", (tools / "haven_native_draw.h").read_bytes())
put(rt / "src/lib/gs/haven_gs_gpu_shaders.h", glsl_header())

p = rt / "include/runtime/gs/gs_cpu_backend.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
def need(text, what):
    if s.count(text) != 1:
        sys.exit("apply_runtime_patches: " + what + " changed - update this script")
need("struct GSRegisters;" + nl, "gs_cpu_backend.h forward declarations")
s = s.replace("struct GSRegisters;" + nl, "struct GSRegisters;" + nl + "struct HavenGsGpu; // haven-local" + nl, 1)
need("            CaptureFrame," + nl + "        };", "GSCpuBackend::Command::Kind")
s = s.replace("            CaptureFrame," + nl + "        };", "            CaptureFrame," + nl + "            HavenReadback, // haven-local" + nl + "        };", 1)
need("    GSTransferSnapshot GetTransferSnapshot() const override;" + nl, "GSCpuBackend public interface")
s = s.replace("    GSTransferSnapshot GetTransferSnapshot() const override;" + nl,
    "    GSTransferSnapshot GetTransferSnapshot() const override;" + nl + nl +
    "    // haven-local: draw on the GPU. makeCurrent binds an OpenGL 4.3 context to the calling (GS) thread." + nl +
    "    void HavenEnableGpu(std::function<bool()> makeCurrent, void *(*getProc)(const char *));" + nl +
    "    // haven-local: palette state for GS command replays." + nl +
    "    void HavenSetClutState(const uint16_t *clut, const uint32_t *cbp);" + nl, 1)
need("    void HavenRecord(const Command &command); // haven-local" + nl, "patch 19 header part")
s = s.replace("    void HavenRecord(const Command &command); // haven-local" + nl,
    "    void HavenRecord(const Command &command); // haven-local" + nl +
    "    // haven-local: GPU renderer (haven_gs_gpu.inl)" + nl +
    "    bool HavenGpuExecute(Command &command);" + nl +
    "    void HavenGpuStart();" + nl +
    "    void HavenGpuSubmit(const GSPrimitiveBatch &batch);" + nl +
    "    void HavenGpuIdleFlush();" + nl +
    "    void HavenGpuReadbackRequest() const;" + nl +
    "    HavenGsGpu *m_havenGpu = nullptr;" + nl +
    "    std::function<bool()> m_havenMakeCurrent;" + nl +
    "    void *(*m_havenGetProc)(const char *) = nullptr;" + nl +
    "    bool m_havenGpuFailed = false;" + nl +
    "    std::atomic<bool> m_havenNeedUpload{false};" + nl, 1)
wr(p, s)

p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
need("    HavenRecord(command); // haven-local" + nl, "patch 19 Execute hook")
s = s.replace("    HavenRecord(command); // haven-local" + nl,
              "    HavenRecord(command); // haven-local" + nl +
              "    if (HavenGpuExecute(command)) // haven-local" + nl + "        return;" + nl, 1)
a = "void GSCpuBackend::FlushNow()" + nl + "{" + nl
need(a, "GSCpuBackend::FlushNow")
s = s.replace(a, a + "    if (m_havenGpu) // haven-local" + nl + "    {" + nl + "        HavenGpuIdleFlush();" + nl + "        return;" + nl + "    }" + nl, 1)
for fn, slot in (("uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const", 6),
                 ("void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const", 7)):
    a = fn + nl + "{" + nl
    need(a, fn)
    s = s.replace(a, a + "    HavenGpuReadbackRequest(); // haven-local" + nl, 1)
a = "    m_vramSize = vramSize;" + nl + "    ResetUnlocked();" + nl
need(a, "GSCpuBackend::InitializeNow")
s = s.replace(a, a + "    m_havenNeedUpload.store(true); // haven-local" + nl, 1)
a = "void GSCpuBackend::ResetNow()" + nl + "{" + nl + "    std::lock_guard<std::mutex> lock(m_mutex);" + nl
need(a, "GSCpuBackend::ResetNow")
s = s.replace(a, a + "    m_havenNeedUpload.store(true); // haven-local" + nl, 1)
# presentation always shows the newest vblank capture: m_vram is not kept current on the GPU path
a = "        behind = m_queueCompleted < m_queueSubmitted;" + nl + "    }" + nl
need(a, "GSCpuBackend::Present")
s = s.replace(a, a + "    if (m_havenMakeCurrent) // haven-local" + nl + "        behind = true;" + nl, 1)
s = s.rstrip() + nl + '#include "haven_gs_gpu.inl" // haven-local' + nl
wr(p, s)

p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "            auto backend = std::make_unique<GSCpuBackend>();" + nl
need(a, "GS backend creation in PS2Runtime::run")
s = s.replace(a, a + "            havenSetupGpu(*backend); // haven-local" + nl, 1)
fn = "void havenGsRecordArm(); // haven-local (gs_cpu_backend.cpp)" + nl
need(fn, "patch 19 runtime part")
s = s.replace(fn, fn + '#include "haven_gs_gpu_glfw.inl" // haven-local' + nl, 1)
wr(p, s)
put(rt / "src/lib/haven_gs_gpu_glfw.inl", (gpu / "haven_gs_gpu_glfw.inl").read_bytes())
put(rt / "src/lib/haven_frame_gen.inl", (gpu / "haven_frame_gen.inl").read_bytes())
changed.append("GPU renderer (PS2X_GS_GPU=1)")


# 21. VU JR/JALR use the jump register's current value. The "branch reads the value from before the
#     previous instruction's write" rule only holds for conditional branches (IBxx); a jump waits for the
#     write (as PCSX2's microVU models it). Haven's renderers do "iaddiu vi1, vi0, 6 / jalr vi11, vi1" to call
#     their clipper; with the old value they jumped into the init routine and never drew the object
#     (no planets on the title screen, no space backgrounds, no sky).
p = rt / "src/lib/vu/ps2_vu1_lower.cpp"
s = rd(p)
a = "uint32_t target = ((uint32_t)(uint16_t)readBranchVi(is) * 8u) & pcMask;"
if s.count(a) != 2:
    sys.exit("apply_runtime_patches: VU JR/JALR code changed - update this script")
s = s.replace(a, "uint32_t target = ((uint32_t)(uint16_t)m_state.vi[is] * 8u) & pcMask; // haven-local: jumps don't use the branch backup")
wr(p, s)
changed.append("VU JR/JALR read the new register value")

# 22. Haven's libm is newlib's DOUBLE version: the EE has no double FPU, so a double travels in one
#     64-bit GPR ($a0, $a1 for pow's second argument) and comes back in $v0. The recompiler binds these
#     names to runtime stubs that assume float in $f12 -> $f0, so e.g. NuTrigInit's sine table held the
#     angle itself instead of its sine, and every rotation matrix (camera, models, planets) was wrong.
p = rt / "src/lib/Kernel/Stubs/LibC.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
def libm(name, old_body, expr):
    global s
    old = ("    void " + name + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl +
           old_body.replace("\n", nl) + "    }" + nl)
    if s.count(old) != 1:
        sys.exit("apply_runtime_patches: libm stub " + name + " changed - update this script")
    new = ("    void " + name + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl +
           "        // haven-local: double in $a0 (and $a1), result in $v0 (soft-float ABI)" + nl +
           "        auto hd = [&](int reg) { uint64_t b = GPR_U64(ctx, reg); double d; std::memcpy(&d, &b, 8); return d; };" + nl +
           "        const double r = " + expr + ";" + nl +
           "        uint64_t out; std::memcpy(&out, &r, 8);" + nl +
           "        SET_GPR_U64(ctx, 2, out);" + nl + "    }" + nl)
    s = s.replace(old, new, 1)
libm("sqrt", "        float arg = ctx->f[12];\n        ctx->f[0] = ::sqrtf(arg);\n", "::sqrt(hd(4))")
libm("sin", "        float arg = ctx->f[12];\n        ctx->f[0] = ::sinf(arg);\n", "::sin(hd(4))")
libm("cos", "        float arg = ctx->f[12];\n        ctx->f[0] = ::cosf(arg);\n", "::cos(hd(4))")
libm("pow", "        float base = ctx->f[12];\n        float exp = ctx->f[14];\n        ctx->f[0] = ::powf(base, exp);\n", "::pow(hd(4), hd(5))")
libm("floor", "        float arg = ctx->f[12];\n        ctx->f[0] = ::floorf(arg);\n", "::floor(hd(4))")
libm("fabs", "        float arg = ctx->f[12];\n        ctx->f[0] = ::fabsf(arg);\n", "::fabs(hd(4))")
if "<cstring>" not in s:
    s = "#include <cstring> // haven-local" + nl + s
wr(p, s)
changed.append("libm double calling convention")

# 23. VU EFU opcode numbers: the lower-special2 table had ERSQRT/ESIN/EATAN/EEXP one slot off
#     (0x77/0x79/0x7C/0x7D). The real encodings (PCSX2's table) are ESQRT 0x78, ERSQRT 0x79, ERCPR 0x7A,
#     WAITP 0x7B, ESIN 0x7C, EATAN 0x7D, EEXP 0x7E. Haven's planet program normalises with ERSQRT, which ran
#     as ESIN, so the Earth's sphere vertices landed in the wrong places (streaky, crystal-looking planet).
p = rt / "src/lib/vu/ps2_vu1_lower.cpp"
s = rd(p)
efu = [("case 0x7D: // EEXP", "case 0x7E: // EEXP"),
       ("case 0x7C: // EATAN", "case 0x7D: // EATAN"),
       ("case 0x79: // ESIN", "case 0x7C: // ESIN"),
       ("case 0x77: // ERSQRT", "case 0x79: // ERSQRT")]
for a, b in efu:   # order matters: move each one before its new number is freed
    if s.count(a) != 1:
        sys.exit("apply_runtime_patches: VU EFU case '" + a + "' changed - update this script")
    s = s.replace(a, b + " (haven-local: renumbered)")
wr(p, s)
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
old_cases = nl.join(["    case 0x76:", "    case 0x77:", "    case 0x78:", "    case 0x79:", "    case 0x7A:", "    case 0x7C:", "    case 0x7D:"])
new_cases = nl.join(["    case 0x76:", "    case 0x78:", "    case 0x79:", "    case 0x7A:", "    case 0x7C:", "    case 0x7D:", "    case 0x7E: // haven-local: EFU renumbered"])
if s.count(old_cases) != 1:
    sys.exit("apply_runtime_patches: VU EFU usage cases changed - update this script")
s = s.replace(old_cases, new_cases)
old_lat = nl.join(["        case 0x71:", "        case 0x72:", "        case 0x77:", "            usage.latency = 18u;"])
new_lat = nl.join(["        case 0x71:", "        case 0x72:", "        case 0x79: // haven-local: ERSQRT", "            usage.latency = 18u;"])
old_lat2 = nl.join(["        case 0x74:", "        case 0x75:", "        case 0x7C:", "            usage.latency = 54u;"])
new_lat2 = nl.join(["        case 0x74:", "        case 0x75:", "        case 0x7D: // haven-local: EATAN", "            usage.latency = 54u;"])
old_lat3 = nl.join(["        case 0x79:", "            usage.latency = 29u;", "            break;", "        case 0x7D:", "            usage.latency = 44u;"])
new_lat3 = nl.join(["        case 0x7C: // haven-local: ESIN", "            usage.latency = 29u;", "            break;", "        case 0x7E: // haven-local: EEXP", "            usage.latency = 44u;"])
for a, b in ((old_lat, new_lat), (old_lat2, new_lat2), (old_lat3, new_lat3)):
    if s.count(a) != 1:
        sys.exit("apply_runtime_patches: VU EFU latency table changed - update this script")
    s = s.replace(a, b)
wr(p, s)
changed.append("VU EFU opcode numbers (ERSQRT/ESIN/EATAN/EEXP)")

# 24. DMA chain length: the chain walker gave up after 4096 tags. Haven's busier scenes (the Traveller's
#     Tales intro with the raccoon mascot) send longer VIF1 chains, so the rest of the frame - the mascot,
#     the leaf platform - was silently dropped ("chain hit tag limit" in the log). Keep a guard against a
#     looping chain, but far above anything a real frame uses.
p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
a = "const int kMaxChainTags = 4096;"
if s.count(a) != 1:
    sys.exit("apply_runtime_patches: DMA chain tag limit changed - update this script")
s = s.replace(a, "const int kMaxChainTags = 1 << 20; // haven-local: was 4096, which cut long VIF1 chains")
wr(p, s)
changed.append("DMA chain tag limit 4096 -> 1M")

# 25. XGKICK copies the packet 16 bytes per two cycles with a modulo per byte; copy each qword in
#     one go when it doesn't wrap past the end of VU1 data memory (same bytes, much cheaper).
p = rt / "src/lib/vu/ps2_vu1_core.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
old = nl.join(["        for (uint32_t i = 0; i < 16u; ++i)",
               "        {",
               "            const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;",
               "            m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];",
               "        }"])
new = nl.join(["        const uint32_t havenBase = (m_xgkick.sourceAddress + m_xgkick.copiedBytes) % m_activeVuDataSize; // haven-local: qword copy",
               "        if (havenBase + 16u <= m_activeVuDataSize)",
               "            std::memcpy(&m_xgkick.packet[m_xgkick.copiedBytes], m_activeVuData + havenBase, 16u);",
               "        else",
               "        for (uint32_t i = 0; i < 16u; ++i)",
               "        {",
               "            const uint32_t source = (m_xgkick.sourceAddress + m_xgkick.copiedBytes + i) % m_activeVuDataSize;",
               "            m_xgkick.packet[m_xgkick.copiedBytes + i] = m_activeVuData[source];",
               "        }"])
if s.count(old) != 1:
    sys.exit("apply_runtime_patches: XGKICK copy loop changed - update this script")
s = s.replace(old, new)
wr(p, s)
changed.append("XGKICK qword copy")

# 26. EE MMI (128-bit multimedia) instructions done lane by lane (tools/haven_mmi.inl). The recompiler
#     (patched by tools/patch_recompiler.py) emits havenMmiExec(ctx, <instruction word>) for every parallel MMI
#     instruction; PS2Recomp's own translations of many of them were wrong (PMULTH/PMADDH summed all products,
#     PEXEW/PEXEH/PROT3W/PREVH/PINTH/PINTEH moved the wrong lanes, ...). Haven's light colours (Wfx3Eval)
#     go through PMULTH/PMADDH/PEXEW: every lit model - the TT mascot first - came out green.
put(rt / "src/lib/haven_mmi.inl", (tools / "haven_mmi.inl").read_bytes())
p = rt / "src/lib/game_overrides.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
s = s.rstrip() + nl + nl + '#include "haven_mmi.inl" // haven-local' + nl + \
    "void havenMmiExec(R5900Context *ctx, uint32_t raw) { HavenMmi::exec(ctx, raw); } // haven-local" + nl
wr(p, s)
changed.append("lane-exact MMI instructions")

# 27. GIF packets parsed on their own thread (tools/haven_gif_thread.inl). Half of every VU1 run's host time
#     was GS::processGIFPacket on the EE thread. The arbiter now hands packets to a worker; GS privileged
#     register accesses and the GS frontend's public entry points first wait for the worker to catch up
#     (havenGifSync). The "native" GIF DMA shortcuts (synchronous, straight from guest memory) are skipped
#     while the worker is on. PS2X_GIF_THREAD=0 = everything inline as before.
put(rt / "src/lib/gs/haven_gif_thread.inl", (tools / "haven_gif_thread.inl").read_bytes())
p = rt / "include/runtime/gs/ps2_gif_arbiter.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    void drain();" + nl
need(a, "GifArbiter::drain decl")
s = s.replace(a, a + "    bool havenSubmitDirect(const uint8_t *data, uint32_t sizeBytes); // haven-local" + nl, 1)
wr(p, s)

p = rt / "src/lib/gs/ps2_gif_arbiter.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "runtime/gs/ps2_gif_arbiter.h"' + nl
need(a, "ps2_gif_arbiter.cpp includes")
s = s.replace(a, a + '#include "haven_gif_thread.inl" // haven-local' + nl, 1)
a = "    for (size_t i = 0; i < m_queue.size(); ++i)" + nl
need(a, "GifArbiter::drain loop")
s = s.replace(a, "    if (havenGifThreaded() && !havenGifIsWorker()) // haven-local: parsed on the GIF worker" + nl +
              "    {" + nl + "        havenGifPush(m_processFn, m_queue);" + nl + "        m_queue.clear();" + nl +
              "        return;" + nl + "    }" + nl + a, 1)
s = s.rstrip() + nl + nl + nl.join([
    "bool GifArbiter::havenSubmitDirect(const uint8_t *data, uint32_t sizeBytes) // haven-local",
    "{",
    "    if (!m_queue.empty() || !m_processFn || !havenGifThreaded() || havenGifIsWorker())",
    "        return false;",
    "    havenGifPushDirect(m_processFn, data, sizeBytes);",
    "    return true;",
    "}", ""])
wr(p, s)

p = rt / "src/lib/gs/gs_frontend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "runtime/gs/gs_frontend.h"' + nl
need(a, "gs_frontend.cpp includes")
s = s.replace(a, a + "void havenGifSync(); // haven-local (haven_gif_thread.inl)" + nl, 1)
for sig in ("void GS::init(", "void GS::reset()", "void GS::processGIFPacket(", "bool GS::processNativePackedGIFPacket(",
            "void GS::uploadImageNative(", "void GS::writeRegister(", "bool GS::clearFramebufferContext(",
            "bool GS::clearActiveFramebuffer(", "uint32_t GS::consumeLocalToHostBytes(", "void GS::setRasterBackend(",
            "uint32_t GS::ReadVram(", "void GS::WriteVram("):
    need(nl + sig, "GS frontend " + sig)
    i = s.index(nl + sig)
    j = s.index(nl + "{" + nl, i) + len(nl + "{" + nl)
    s = s[:j] + "    havenGifSync(); // haven-local: GIF packets queued so far reach the GS first" + nl + s[j:]
wr(p, s)

p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    if (isGsPrivReg(address))" + nl + "    {" + nl
if s.count(a) < 4:
    sys.exit("apply_runtime_patches: GS privileged register accesses in ps2_memory.cpp changed - update patch 27")
s = s.replace(a, a + "        havenGifSync(); // haven-local: packets queued for the GIF worker change CSR/SIGLBLID" + nl)
sd = "    if (m_gifArbiter)" + nl + "        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);" + nl
if s.count(sd) == 1:
    s = s.replace(sd, "    if (drainImmediately && m_gifArbiter && m_gifArbiter->havenSubmitDirect(data, sizeBytes)) // haven-local" + nl +
                      "        return;" + nl + sd, 1)
a = "    if (!m_rdram || !m_gsVRAM || m_path3Masked)" + nl + "        return false;" + nl
if s.count(a) != 2:
    sys.exit("apply_runtime_patches: native GIF chain shortcuts changed - update patch 27")
s = s.replace(a, "    if (!m_rdram || !m_gsVRAM || m_path3Masked || havenGifThreaded()) // haven-local: async GIF path instead" + nl +
              "        return false;" + nl)
i = s.index("#include")
s = s[:i] + "void havenGifSync(); bool havenGifThreaded(); // haven-local (gs/haven_gif_thread.inl)" + nl + s[i:]
wr(p, s)
changed.append("GIF packets on their own thread")

# 28. VIF1 + VU1 on their own thread (tools/haven_vu1_thread.inl). In busy scenes VU1 took 60-75% of the EE
#     thread. VIF1 DMA transfers are now copied into jobs that a worker thread runs (VIF1 commands, VU1
#     programs, XGKICK/DIRECT -> GIF arbiter) while the game goes on. EE accesses to VU memory, VIF1 register
#     writes/FIFO, GIF arbiter use from the EE and everything that waits for the GIF worker first wait for the
#     VU1 worker (havenVu1Sync). PS2X_VU1_THREAD=0 = everything inline as before.
put(rt / "src/lib/haven_vu1_thread.inl", (tools / "haven_vu1_thread.inl").read_bytes())
p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
def ins_after(s, anchor, text, what):
    need(anchor, what)
    if s.count(anchor) != 1:
        sys.exit("apply_runtime_patches: " + what + " is not unique - update patch 28")
    return s.replace(anchor, anchor + text, 1)
a = "bool PS2Memory::initialize(size_t ramSize)" + nl
need(a, "PS2Memory::initialize")
s = s.replace(a, '#include "haven_vu1_thread.inl" // haven-local' + nl + nl + a, 1)
s = ins_after(s, "const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const" + nl + "{" + nl,
              "    if (physAddr >= PS2_VU0_CODE_BASE && physAddr < PS2_VU1_DATA_BASE + PS2_VU1_DATA_SIZE)" + nl +
              "        havenVu1Sync(kHavenVu1SyncVuMem); // haven-local: VU memory belongs to the VU1 worker" + nl, "mapVuMemory")
s = ins_after(s, "    if (!scratch && physAddr == 0x10005000u) // VIF1_FIFO" + nl + "    {" + nl,
              "        havenVu1Sync(kHavenVu1SyncVifFifo); // haven-local" + nl, "VIF1 FIFO write")
s = ins_after(s, "    if (address >= 0x10003C00u && address < 0x10003E00u)" + nl + "    {" + nl,
              "        havenVu1Sync(kHavenVu1SyncVifReg); // haven-local: VIF1 state belongs to the VU1 worker" + nl, "VIF1 register write")
for sig in ("void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)",
            "void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)"):
    s = ins_after(s, sig + nl + "{" + nl,
                  "    havenVu1Sync(kHavenVu1SyncGif); // haven-local: no-op on the VU1 worker" + nl, sig)
s = ins_after(s, "void PS2Memory::processPendingTransfers()" + nl + "{" + nl,
  "    // haven-local: VIF1 and GIF (PATH3) transfers are copied and run on the VU1 worker, in kick order" + nl +
  "    const bool havenVu1Async = havenVu1Threaded() && !havenVu1IsWorker();" + nl +
  "    std::vector<std::vector<uint8_t>> havenGifJobs;" + nl +
  "    auto havenCopyJob = [&](auto &p, std::vector<uint8_t> &job) -> bool" + nl +
  "    {" + nl +
  "        if (!p.chainData.empty())" + nl +
  "        {" + nl +
  "            job = std::move(p.chainData);" + nl +
  "            return true;" + nl +
  "        }" + nl +
  "        if (p.qwc == 0)" + nl +
  "            return false;" + nl +
  "        uint32_t srcPhys = 0;" + nl +
  "        try { srcPhys = translateAddress(p.srcAddr); } catch (const std::exception &) { return false; }" + nl +
  "        const uint8_t *base = p.fromScratchpad ? m_scratchpad : m_rdram;" + nl +
  "        const uint32_t limit = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;" + nl +
  "        uint64_t bytesLeft = std::min<uint64_t>(static_cast<uint64_t>(p.qwc) * 16ull, 64ull << 20);" + nl +
  "        job.reserve(static_cast<size_t>(bytesLeft));" + nl +
  "        while (bytesLeft > 0)" + nl +
  "        {" + nl +
  "            if (srcPhys >= limit)" + nl +
  "                srcPhys = 0;" + nl +
  "            const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(bytesLeft, limit - srcPhys));" + nl +
  "            if (chunk == 0)" + nl +
  "                break;" + nl +
  "            job.insert(job.end(), base + srcPhys, base + srcPhys + chunk);" + nl +
  "            bytesLeft -= chunk;" + nl +
  "            srcPhys += chunk;" + nl +
  "        }" + nl +
  "        return !job.empty();" + nl +
  "    };" + nl +
  "    const auto havenJobFn = [this](int kind, const uint8_t *d, uint32_t n)" + nl +
  "    {" + nl +
  "        if (kind == 0)" + nl +
  "            processVIF1Data(d, n);" + nl +
  "        else" + nl +
  "            submitGifPacket(GifPathId::Path3, d, n, false);" + nl +
  "        if (m_gifArbiter)" + nl +
  "            m_gifArbiter->drain();" + nl +
  "    };" + nl, "processPendingTransfers")
s = ins_after(s, "    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)" + nl + "    {" + nl +
                 "        auto &p = m_pendingGifTransfers[idx];" + nl,
  "        if (havenVu1Async) // haven-local: queued after this batch's VIF1 jobs (PATH1/2 drain before PATH3)" + nl +
  "        {" + nl +
  "            std::vector<uint8_t> job;" + nl +
  "            if (havenCopyJob(p, job))" + nl +
  "            {" + nl +
  "                m_seenGifCopy = true;" + nl +
  "                m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);" + nl +
  "                havenGifJobs.push_back(std::move(job));" + nl +
  "            }" + nl +
  "            continue;" + nl +
  "        }" + nl, "GIF pending-transfer loop")
a = "    for (auto &p : m_pendingVif1Transfers)" + nl + "    {" + nl
s = ins_after(s, a,
  "        if (havenVu1Async) // haven-local: run it on the VU1 worker" + nl +
  "        {" + nl +
  "            std::vector<uint8_t> job;" + nl +
  "            if (havenCopyJob(p, job))" + nl +
  "                havenVu1Push(havenJobFn, 0, std::move(job));" + nl +
  "            continue;" + nl +
  "        }" + nl, "VIF1 pending-transfer loop")
a = "    m_pendingVif1Transfers.clear();" + nl + nl + "    if (m_gifArbiter)" + nl + "        m_gifArbiter->drain();" + nl
need(a, "processPendingTransfers arbiter drain")
s = s.replace(a, "    m_pendingVif1Transfers.clear();" + nl +
              "    for (std::vector<uint8_t> &job : havenGifJobs) // haven-local" + nl +
              "        havenVu1Push(havenJobFn, 1, std::move(job));" + nl + nl +
              "    if (m_gifArbiter && !havenVu1Async) // haven-local: the VU1 worker drains what it submits" + nl +
              "        m_gifArbiter->drain();" + nl, 1)
wr(p, s)

p = rt / "src/lib/Kernel/Stubs/GS.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
i = s.index("#include")
s = s[:i] + "void havenGifSync(); // haven-local (gs/haven_gif_thread.inl): also waits for the VU1 worker" + nl + s[i:]
for fn in ("sceGsPutDispEnv", "sceGsSwapDBuffDc", "sceGsSwapDBuff", "sceGsSyncV", "sceGsSyncPath", "sceGsPutDrawEnv"):
    sig = "    void " + fn + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl
    need(sig, "GS stub " + fn)
    s = s.replace(sig, sig + "        havenGifSync(); // haven-local: drawing queued so far reaches the GS before the display changes" + nl, 1)
wr(p, s)
changed.append("VIF1/VU1 on their own thread")

# 29. Native GS bypass + OpenGL hardware rasterizer (tools/haven_native_draw.h + tools/gpu/haven_native_gl.inl):
#     Native VU1 renderers emit compact HavenNativePacketHeader + HavenNativeVertex[] strips into the ordered
#     GIF stream. GS::processGIFPacket forwards the entire strip in one SubmitNativeStrip() call straight into
#     HavenNativeGl's OpenGL 4.3 hardware VBO/FBO/texture-cache pipeline (bypassing GIF parsing, per-triangle
#     batches, 16x16 CPU tile binning, and compute rasterization). Unsupported states and CPU mode fall back
#     seamlessly to the emulated GS path. PS2X_NATIVE_GS=0 / PS2X_NATIVE_GL=0 disable each layer independently.
p = rt / "include/runtime/gs/gs_backend.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "runtime/gs/gs_types.h"' + nl
need(a, "gs_backend.h includes")
s = s.replace(a, a + '#include "runtime/gs/haven_native_draw.h" // haven-local' + nl, 1)
a = "    virtual void Submit(const GSPrimitiveBatch &batch) = 0;" + nl
need(a, "GSRasterBackend::Submit")
s = s.replace(a, a + nl.join([
    "    // haven-local: direct native strip/fan submission (default unpacks to Submit() for CPU/sink backends)",
    "    virtual void SubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count)",
    "    {",
    "        if (!verts || count < 2u) return;",
    "        GSPrimitiveBatch batch{};",
    "        batch.state = state;",
    "        batch.vertexCount = 3u;",
    "        auto cvt = [](const HavenNativeVertex &nv) -> GSVertex {",
    "            GSVertex v{};",
    "            v.x = nv.x; v.y = nv.y; v.z = nv.z; v.s = nv.s; v.t = nv.t; v.q = nv.q;",
    "            v.r = static_cast<uint8_t>(nv.rgba & 0xFFu); v.g = static_cast<uint8_t>((nv.rgba >> 8) & 0xFFu);",
    "            v.b = static_cast<uint8_t>((nv.rgba >> 16) & 0xFFu); v.a = static_cast<uint8_t>((nv.rgba >> 24) & 0xFFu);",
    "            v.u = nv.u; v.v = nv.v; v.fog = nv.fog;",
    "            return v;",
    "        };",
    "        if (state.prim.type == GS_PRIM_SPRITE) {",
    "            batch.vertexCount = 2u;",
    "            for (uint32_t i = 0; i + 1u < count; i += 2u) if (!verts[i + 1u].adc) {",
    "                batch.vertices[0] = cvt(verts[i]); batch.vertices[1] = cvt(verts[i + 1u]);",
    "                Submit(batch);",
    "            }",
    "        } else if (count < 3u) {",
    "            return;",
    "        } else if (state.prim.type == GS_PRIM_TRIANGLE) {",
    "            for (uint32_t i = 0; i + 2u < count; i += 3u) if (!verts[i + 2u].adc) {",
    "                batch.vertices[0] = cvt(verts[i]); batch.vertices[1] = cvt(verts[i + 1u]); batch.vertices[2] = cvt(verts[i + 2u]);",
    "                Submit(batch);",
    "            }",
    "        } else if (state.prim.type == GS_PRIM_TRISTRIP) {",
    "            for (uint32_t i = 2u; i < count; ++i) if (!verts[i].adc) {",
    "                batch.vertices[0] = cvt(verts[i - 2u]); batch.vertices[1] = cvt(verts[i - 1u]); batch.vertices[2] = cvt(verts[i]);",
    "                Submit(batch);",
    "            }",
    "        } else if (state.prim.type == GS_PRIM_TRIFAN) {",
    "            batch.vertices[0] = cvt(verts[0]);",
    "            for (uint32_t i = 2u; i < count; ++i) if (!verts[i].adc) {",
    "                batch.vertices[1] = cvt(verts[i - 1u]); batch.vertices[2] = cvt(verts[i]);",
    "                Submit(batch);",
    "            }",
    "        }",
    "    }", ""]), 1)
wr(p, s)

p = rt / "include/runtime/gs/gs_cpu_backend.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    void Submit(const GSPrimitiveBatch &batch) override;" + nl
need(a, "GSCpuBackend::Submit decl")
s = s.replace(a, a + "    void SubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count) override; // haven-local" + nl, 1)
a = "            HavenReadback, // haven-local" + nl
need(a, "GSCpuBackend::Command::Kind HavenReadback")
s = s.replace(a, a + "            HavenNativeStrip, // haven-local" + nl, 1)
a = "    void HavenGpuSubmit(const GSPrimitiveBatch &batch);" + nl
need(a, "GSCpuBackend::HavenGpuSubmit decl")
s = s.replace(a, a + "    void HavenGpuSubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count);" + nl, 1)
wr(p, s)

p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)" + nl
need(a, "GSCpuBackend::Submit def")
s = s.replace(a, nl.join([
    "void GSCpuBackend::SubmitNativeStrip(const GSDrawState &state, const HavenNativeVertex *verts, uint32_t count) // haven-local",
    "{",
    "    if (!verts || count < 2u)",
    "        return;",
    "    if (m_async && m_havenMakeCurrent)",
    "    {",
    "        Command command;",
    "        command.kind = Command::Kind::HavenNativeStrip;",
    "        command.batch.state = state;",
    "        const size_t bytes = static_cast<size_t>(count) * sizeof(HavenNativeVertex);",
    "        command.data.resize(bytes);",
    "        std::memcpy(command.data.data(), verts, bytes);",
    "        Enqueue(std::move(command));",
    "        return;",
    "    }",
    "    GSRasterBackend::SubmitNativeStrip(state, verts, count);",
    "}", "", ""]) + a, 1)
a = "    case Command::Kind::CaptureFrame:" + nl + "        CaptureFrameNow(command.display);" + nl
need(a, "GSCpuBackend::Execute switch")
s = s.replace(a, nl.join([
    "    case Command::Kind::HavenNativeStrip: // haven-local: CPU fallback if GPU init failed",
    "    {",
    "        const uint32_t count = static_cast<uint32_t>(command.data.size() / sizeof(HavenNativeVertex));",
    "        if (count >= 2u)",
    "            GSRasterBackend::SubmitNativeStrip(command.batch.state, reinterpret_cast<const HavenNativeVertex *>(command.data.data()), count);",
    "        break;",
    "    }", ""]) + a, 1)
wr(p, s)

p = rt / "src/lib/gs/gs_frontend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    if (!data || sizeBytes < 16 || !m_backend)" + nl + "        return;" + nl
need(a, "GS::processGIFPacket prologue")
s = s.replace(a, a + nl.join([
    "    if (sizeBytes >= sizeof(HavenNativePacketHeader)) // haven-local: direct native draw packet",
    "    {",
    "        HavenNativePacketHeader hdr{};",
    "        std::memcpy(&hdr, data, sizeof(hdr));",
    "        if (hdr.magic0 == kHavenNativeMagic0 && hdr.magic1 == kHavenNativeMagic1)",
    "        {",
    "            const size_t needBytes = sizeof(HavenNativePacketHeader) + static_cast<size_t>(hdr.vertexCount) * sizeof(HavenNativeVertex);",
    "            if (sizeBytes >= needBytes)",
    "            {",
    "                if (hdr.pre)",
    "                    writeRegisterUnlocked(GS_REG_PRIM, hdr.primReg & 0x7FFu);",
    "                m_curQ = 1.0f;",
    "                m_vtxCount = 0;",
    "                if (hdr.vertexCount >= 2u)",
    "                {",
    "                    const GSPrimitiveBatch dummy = buildDrawBatch(0);",
    "                    if (m_hasPreferredDisplaySource && dummy.state.context.frame.fbp == m_preferredDisplayDestFbp)",
    "                        m_hasPreferredDisplaySource = false;",
    "                    m_backend->SubmitNativeStrip(dummy.state,",
    "                                                 reinterpret_cast<const HavenNativeVertex *>(data + sizeof(HavenNativePacketHeader)),",
    "                                                 hdr.vertexCount);",
    "                }",
    "            }",
    "            return;",
    "        }",
    "    }", ""]), 1)
wr(p, s)
changed.append("native GS bypass + OpenGL hardware rasterizer")

# 30. Zero-readback direct OpenGL presentation (tools/gpu/haven_gs_gpu.inl + haven_gs_gpu_glfw.inl):
#     CaptureFrame decodes the active PS2 display framebuffer(s) straight from bufVram on the GPU into a
#     triple-buffered shared GL_TEXTURE_2D. UploadFrame swaps tex.id with a GPU-only glWaitSync fence,
#     eliminating the 4 MB/vblank PCIe readback, CPU unswizzling, and UpdateTexture upload.
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;" + nl
need(a, "UploadFrame needsLatch anchor")
s = s.replace(a, nl.join([
    "    extern bool havenTryDirectPresent(unsigned int &texId, uint32_t &outWidth, uint32_t &outHeight); // haven-local",
    "    if (havenTryDirectPresent(tex.id, outWidth, outHeight)) // haven-local: zero-readback GPU presentation",
    "    {",
    "        tex.width = static_cast<int>(outWidth);",
    "        tex.height = static_cast<int>(outHeight);",
    "        s_lastWidth = outWidth;",
    "        s_lastHeight = outHeight;",
    "        s_hasUploadedFrame = true;",
    "        return;",
    "    }", ""]) + a, 1)
a = "    Texture2D frameTex = LoadTextureFromImage(blank);" + nl
need(a, "PS2Runtime::run frameTex creation")
s = s.replace(a, a + "    const unsigned int havenOrigFrameTexId = frameTex.id; // haven-local" + nl, 1)
a = "    UnloadTexture(frameTex);" + nl
need(a, "PS2Runtime::run UnloadTexture")
s = s.replace(a, "    frameTex.id = havenOrigFrameTexId; // haven-local" + nl + a, 1)
wr(p, s)
changed.append("zero-readback direct GL presentation")

# 31. Pre-rendered PSS cutscenes (VID_NTSC.PSS after a level, INTRO_30.PSS):
#   a) Audio: sceSdRemote / sceSdRemoteInit / sceSdTransToIOP / sceSdCallBack were fake HLE stubs - BlockTrans
#      never reached the IOP, so the movie's PCM was never played. They now do what Haven's own libsdr code
#      does (SIF RPC 0x80000701 to SDRDRV.IRX on the emulated IOP, whose libsd streams the PCM through SPU2
#      AutoDMA). PS2X_SDREMOTE_HLE=1 = old fake stubs.
#   b) Speed: the movie player (Sony ezmpeg) spins readMpeg -> switchThread (RotateThreadReadyQueue) while it
#      waits for the IOP / the next picture. Each round accounted only a few hundred EE cycles, so the game
#      needed tens of thousands of host thread switches per vblank and the guest vblank rate fell to ~25/s
#      (the movie ran in slow motion and the IOP got the cycles of a thread that was doing nothing).
#      RotateThreadReadyQueue now accounts PS2X_ROTATE_CYCLES (default 16384) EE cycles; only the movie
#      player calls it in Haven.
#   c) PSS demux erased every pack/packet from the front of a std::vector (O(n^2) for the 320 KB the game
#      hands over per call): HavenHeadVec makes the front erase O(1) (same output, 7x faster per call).
#   d) PS2X_PERF_LOG: "[haven-fmv]" line (demux calls / host time, pictures, sceSdRemote calls, rotates).
p = rt / "src/lib/Kernel/Stubs/MPEG.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
def L(*lines):
    return nl.join(lines) + nl
a = '#include "Syscalls/Helpers/State.h"' + nl
need(a, "MPEG.cpp State.h include")
s = s.replace(a, a + L(
    "",
    "// haven-local: vector with an O(1) front erase (a head offset, compacted on append) for the PSS demux",
    "// buffers; processPssBuffer erases every pack / packet from the front.",
    "template <typename T>",
    "struct HavenHeadVec",
    "{",
    "    std::vector<T> v;",
    "    size_t head = 0;",
    "    size_t size() const noexcept { return v.size() - head; }",
    "    bool empty() const noexcept { return size() == 0u; }",
    "    T *data() noexcept { return v.data() + head; }",
    "    const T *data() const noexcept { return v.data() + head; }",
    "    T &operator[](size_t i) noexcept { return v[head + i]; }",
    "    const T &operator[](size_t i) const noexcept { return v[head + i]; }",
    "    T *begin() noexcept { return data(); }",
    "    T *end() noexcept { return v.data() + v.size(); }",
    "    const T *begin() const noexcept { return data(); }",
    "    const T *end() const noexcept { return v.data() + v.size(); }",
    "    void compact()",
    "    {",
    "        if (head != 0u)",
    "        {",
    "            v.erase(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(head));",
    "            head = 0u;",
    "        }",
    "    }",
    "    template <typename It>",
    "    void insert(T *, It first, It last) // appends only",
    "    {",
    "        compact();",
    "        v.insert(v.end(), first, last);",
    "    }",
    "    void reserve(size_t n) { compact(); v.reserve(n); }",
    "    void push_back(const T &x) { v.push_back(x); }",
    "    void erase(T *first, T *last) noexcept // front erases only",
    "    {",
    "        head += static_cast<size_t>(last - first);",
    "        if (head >= v.size())",
    "        {",
    "            v.clear();",
    "            head = 0u;",
    "        }",
    "    }",
    "    void clear() noexcept",
    "    {",
    "        v.clear();",
    "        head = 0u;",
    "    }",
    "};",
    "",
    "// haven-local: [haven-fmv] perf line (PS2X_PERF_LOG)",
    "std::atomic<uint64_t> g_havenRotateCount{0};      // Kernel/Syscalls/Thread.cpp",
    "std::atomic<uint64_t> g_havenSdRemoteCount{0};    // Kernel/Stubs/Audio.cpp",
    "extern std::atomic<uint64_t> g_havenIopRpcCycles;  // ps2xIOP iop_emulator.cpp (patch 32)",
    "static std::atomic<uint64_t> s_havenFmvDemuxCalls{0}, s_havenFmvDemuxNs{0}, s_havenFmvDemuxBytes{0};",
    "static std::atomic<uint64_t> s_havenFmvPictures{0}, s_havenFmvPicNs{0};",
    "struct HavenFmvTimer",
    "{",
    "    std::atomic<uint64_t> &ns;",
    "    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();",
    "    explicit HavenFmvTimer(std::atomic<uint64_t> &n) : ns(n) {}",
    "    ~HavenFmvTimer()",
    "    {",
    "        ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),",
    "                     std::memory_order_relaxed);",
    "    }",
    "};",
    "static void havenFmvReport()",
    "{",
    "    static const bool on = std::getenv(\"PS2X_PERF_LOG\") != nullptr;",
    "    if (!on)",
    "        return;",
    "    static std::mutex m;",
    "    static auto last = std::chrono::steady_clock::now();",
    "    std::lock_guard<std::mutex> lock(m);",
    "    const auto now = std::chrono::steady_clock::now();",
    "    const double secs = std::chrono::duration<double>(now - last).count();",
    "    if (secs < 5.0)",
    "        return;",
    "    last = now;",
    "    std::fprintf(stderr, \"[haven-fmv] per s: demux %.0f calls (%.1f ms, %.0f KB) | pictures %.0f (%.1f ms) | sceSdRemote %.0f | rotate %.0f | IOP inside RPCs %.1f ms\\n\",",
    "                 s_havenFmvDemuxCalls.exchange(0) / secs, s_havenFmvDemuxNs.exchange(0) / 1e6 / secs, s_havenFmvDemuxBytes.exchange(0) / 1024.0 / secs,",
    "                 s_havenFmvPictures.exchange(0) / secs, s_havenFmvPicNs.exchange(0) / 1e6 / secs,",
    "                 g_havenSdRemoteCount.exchange(0) / secs, g_havenRotateCount.exchange(0) / secs,",
    "                 g_havenIopRpcCycles.exchange(0) / 36864.0 / secs);",
    "}",
))
for old, new in [
    ("            std::vector<uint8_t> pssBuffer;" + nl + "            std::vector<uint32_t> pssGuestAddrs;" + nl,
     "            HavenHeadVec<uint8_t> pssBuffer; // haven-local: O(1) front erase" + nl + "            HavenHeadVec<uint32_t> pssGuestAddrs;" + nl),
    ("        size_t findStartCode(const std::vector<uint8_t> &buffer, size_t from)" + nl,
     "        template <typename Buffer> // haven-local: std::vector or HavenHeadVec" + nl + "        size_t findStartCode(const Buffer &buffer, size_t from)" + nl),
    ("            std::vector<uint8_t> &buffer = playback.pssBuffer;" + nl + "            std::vector<uint32_t> &guestAddrs = playback.pssGuestAddrs;" + nl,
     "            auto &buffer = playback.pssBuffer; // haven-local" + nl + "            auto &guestAddrs = playback.pssGuestAddrs;" + nl),
    ("            std::vector<uint8_t> &buffer = playback.pssBuffer;" + nl + nl + "            while (true)" + nl,
     "            auto &buffer = playback.pssBuffer; // haven-local" + nl + nl + "            while (true)" + nl),
]:
    need(old, "MPEG.cpp demux buffer: " + old.strip()[:50])
    s = s.replace(old, new, 1)
for fn, extra in [("sceMpegDemuxPss", "s_havenFmvDemuxBytes.fetch_add(getRegU32(ctx, 6), std::memory_order_relaxed);"),
                  ("sceMpegDemuxPssRing", "s_havenFmvDemuxBytes.fetch_add(getRegU32(ctx, 6), std::memory_order_relaxed);")]:
    a = "    void " + fn + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl
    need(a, "MPEG.cpp " + fn)
    s = s.replace(a, a + L("        havenFmvReport(); // haven-local",
                           "        s_havenFmvDemuxCalls.fetch_add(1u, std::memory_order_relaxed);",
                           "        " + extra,
                           "        HavenFmvTimer havenFmvTimer_(s_havenFmvDemuxNs);"), 1)
a = "    void sceMpegGetPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl
need(a, "MPEG.cpp sceMpegGetPicture")
s = s.replace(a, a + L("        havenFmvReport(); // haven-local",
                       "        s_havenFmvPictures.fetch_add(1u, std::memory_order_relaxed);",
                       "        HavenFmvTimer havenFmvTimer_(s_havenFmvPicNs);"), 1)
if "#include <chrono>" not in s:
    s = s.replace("#include <deque>" + nl, "#include <deque>" + nl + "#include <chrono> // haven-local" + nl, 1)
wr(p, s)

p = rt / "src/lib/Kernel/Syscalls/Thread.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "runtime/ee_scheduler.h"' + nl
need(a, "Thread.cpp ee_scheduler include")
s = s.replace(a, a + L("#include <atomic> // haven-local", "#include <cstdlib>",
                       "extern std::atomic<uint64_t> g_havenRotateCount; // haven-local (MPEG.cpp)"), 1)
a = ("            EeScheduler &ee = scheduler(rdram, ctx, runtime);" + nl +
     "            const int result = ee.rotateReadyQueue(static_cast<int>(getRegU32(ctx, 4)), interruptSafe);" + nl)
need(a, "Thread.cpp rotateReadyQueueImpl")
s = s.replace(a, nl.join([
    "            EeScheduler &ee = scheduler(rdram, ctx, runtime);",
    "            // haven-local: a thread that rotates the ready queue is waiting for another thread / the IOP;",
    "            // charge it some EE time so a spin loop does not need tens of thousands of host thread",
    "            // switches per vblank (the PSS movie player). PS2X_ROTATE_CYCLES=0 = off.",
    "            ::g_havenRotateCount.fetch_add(1u, std::memory_order_relaxed);",
    "            if (!interruptSafe)",
    "            {",
    "                static const uint32_t s_rotateCycles = []() -> uint32_t {",
    "                    const char *e = std::getenv(\"PS2X_ROTATE_CYCLES\");",
    "                    return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 16384u;",
    "                }();",
    "                if (s_rotateCycles != 0u)",
    "                    ee.accountCycles(s_rotateCycles);",
    "            }", ""]) + a.split(nl, 1)[1], 1)
wr(p, s)

p = rt / "src/lib/Kernel/Stubs/Audio.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "Audio.h"' + nl
need(a, "Audio.cpp Audio.h include")
s = s.replace(a, a + L('#include "Syscalls/RPC.h" // haven-local', "#include <atomic>",
                       "extern std::atomic<uint64_t> g_havenSdRemoteCount; // haven-local (MPEG.cpp)"), 1)
a = "namespace ps2_stubs" + nl + "{" + nl + "    namespace" + nl + "    {" + nl
need(a, "Audio.cpp namespace")
s = s.replace(a, a + (tools / "haven_sdremote.inl").read_text().replace("\n", nl), 1)
for fn, hook in [("sceSdCallBack", "havenSdCallBack"), ("sceSdRemote", "havenSdRemote"),
                 ("sceSdRemoteInit", "havenSdRemoteInit"), ("sceSdTransToIOP", "havenSdTransToIOP")]:
    a = "    void " + fn + "(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)" + nl + "    {" + nl
    need(a, "Audio.cpp " + fn)
    s = s.replace(a, a + "        if (" + hook + "(rdram, ctx, runtime)) // haven-local: real SDRDRV RPC" + nl + "            return;" + nl, 1)
wr(p, s)
changed.append("PSS cutscenes: sceSdRemote via IOP, rotate cycles, O(1) demux erase, [haven-fmv]")

# 32. IOP time ran ahead of EE time during the PSS movie (audio = static). An RPC handler that has to wait
#     (higher-priority IOP thread ready, or WaitSema / WaitEventFlag / DelayThread inside the handler) runs the
#     IOP right there, outside the EE cycle count. The movie player polls sceSdRemote ~7700 times per second,
#     so the IOP (and its SPU2) ran ~1.7x real time ("audio_rate=83749"): the AutoDMA ring was played faster
#     than the EE refilled it and the surplus was dropped -> noise. Now the IOP cycles an RPC spends are (a)
#     a debt the IOP repays out of the next EE cycles, and (b) charged to the EE (a blocking RPC takes that
#     long on the console too), so IOP time == EE time again. PS2X_IOP_RPC_SYNC=0 = off.
#     [haven-fmv] shows the IOP ms per second spent inside RPCs.
p = rt.parent / "ps2xIOP/src/emulator/iop_emulator.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "iop_emulator_const.h"' + nl
need(a, "iop_emulator.cpp includes")
s = s.replace(a, a + L(
    "#include <atomic> // haven-local",
    "#include <cstdlib>",
    "",
    "// haven-local: IOP cycles spent inside RPC handlers, to be charged to the EE (ps2_runtime.cpp) / logged (MPEG.cpp).",
    "std::atomic<uint64_t> g_havenIopRpcCharge{0};",
    "std::atomic<uint64_t> g_havenIopRpcCycles{0};",
    "static bool havenIopRpcSyncOn()",
    "{",
    "    static const bool on = []() { const char *e = std::getenv(\"PS2X_IOP_RPC_SYNC\"); return !(e && e[0] == '0'); }();",
    "    return on;",
    "}"), 1)
a = "        uint64_t eeCycleCarry = 0;" + nl
need(a, "IopEmulator::Impl eeCycleCarry member")
s = s.replace(a, a + "        uint64_t rpcAhead = 0; // haven-local: IOP cycles run inside RPCs, not yet covered by EE time" + nl, 1)
a = "            eeCycleCarry = 0;" + nl
need(a, "IopEmulator::Impl reset eeCycleCarry")
s = s.replace(a, a + "            rpcAhead = 0; // haven-local" + nl, 1)
a = ("        RpcResult handleRpc(const RpcRequest &request)" + nl + "        {" + nl +
     "            const int priority = rpc.serverPriority(request.sid);" + nl)
need(a, "IopEmulator::Impl::handleRpc head")
s = s.replace(a, a.replace("        {" + nl, "        {" + nl + "            const uint64_t havenRpcStart = totalCycles; // haven-local" + nl), 1)
a = "            return rpc.handleRpc(request, *this);" + nl + "        }" + nl
need(a, "IopEmulator::Impl::handleRpc tail")
s = s.replace(a, L(
    "            RpcResult havenResult = rpc.handleRpc(request, *this);",
    "            // haven-local: the IOP just ran ahead of the EE; repay it from EE time (see runEeCycles).",
    "            const uint64_t havenSpent = totalCycles - havenRpcStart;",
    "            if (havenSpent != 0u && havenIopRpcSyncOn())",
    "            {",
    "                rpcAhead += havenSpent;",
    "                ::g_havenIopRpcCharge.fetch_add(havenSpent, std::memory_order_relaxed);",
    "                ::g_havenIopRpcCycles.fetch_add(havenSpent, std::memory_order_relaxed);",
    "            }",
    "            return havenResult;",
    "        }"), 1)
a = ("        const uint64_t iopCycles = total / 8u;" + nl + "        m_impl->eeCycleCarry = total % 8u;" + nl)
need(a, "IopEmulator::runEeCycles")
s = s.replace(a, L(
    "        uint64_t iopCycles = total / 8u;",
    "        m_impl->eeCycleCarry = total % 8u;",
    "        if (m_impl->rpcAhead != 0u) // haven-local: these cycles already ran inside an RPC",
    "        {",
    "            const uint64_t pay = std::min(m_impl->rpcAhead, iopCycles);",
    "            m_impl->rpcAhead -= pay;",
    "            iopCycles -= pay;",
    "        }"), 1)
wr(p, s)

p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = ("ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)" + nl +
     "{" + nl +
     "    auto scope = m_iopHost->enterCall(ctx, rdram);" + nl +
     "    request.callToken = scope.token();" + nl +
     "    return m_iopSubsystem->handleRpc(request);" + nl +
     "}" + nl)
need(a, "PS2Runtime::handleIopRpc")
s = s.replace(a, L(
    "extern std::atomic<uint64_t> g_havenIopRpcCharge; // haven-local (ps2xIOP iop_emulator.cpp)",
    "",
    "ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)",
    "{",
    "    ps2x::iop::RpcResult result{};",
    "    {",
    "        auto scope = m_iopHost->enterCall(ctx, rdram);",
    "        request.callToken = scope.token();",
    "        result = m_iopSubsystem->handleRpc(request);",
    "    }",
    "    // haven-local: a blocking RPC costs the EE the IOP time the server needed (8 EE cycles per IOP cycle).",
    "    // The IOP already ran those cycles and skips them when the EE time arrives, so the two stay in step.",
    "    const uint64_t iopSpent = ::g_havenIopRpcCharge.exchange(0u, std::memory_order_relaxed);",
    "    if (iopSpent != 0u && m_eeScheduler)",
    "        m_eeScheduler->accountCycles(static_cast<uint32_t>(std::min<uint64_t>(iopSpent * 8u, 0x40000000u)));",
    "    return result;",
    "}"), 1)
if "#include <atomic>" not in s:
    s = s.replace('#include "ps2x/iop/iop_subsystem.h"' + nl, '#include "ps2x/iop/iop_subsystem.h"' + nl + "#include <atomic> // haven-local" + nl, 1)
wr(p, s)
changed.append("IOP time inside RPCs charged to the EE (PSS audio speed)")

# 33. MPEG end-of-stream (Bug 0: white screen hang after INTRO_30.PSS / VID_NTSC.PSS finishes).
#     Haven reads PSS movies with NuFileRead (sceCdRead), never sceCdStRead, so notifyMpegCdStreamEof()
#     is never called and currentCdStreamEofSeen stays false forever. Both INTRO_30.PSS and VID_NTSC.PSS
#     end with MPEG_program_end_code (0x000001B9), which sets playback.streamEnded = true and flushes
#     FFmpeg into decodedFrames. Upstream sceMpegIsEnd required currentCdStreamEofSeen && streamEnded,
#     so decBs0 spun forever on an empty queue and readMpeg spun forever waiting for videoDecMain to set
#     VD_STATE_END. Also return 1 as soon as the final frame has been handed out by sceMpegGetPicture
#     (matching hardware libmpeg; videoDecMain drains voBuf via vblankHandler afterward) and wake any
#     sceMpegGetPicture waiter if 0x000001B9 sets streamEnded without adding new decoded frames.
p = rt / "src/lib/Kernel/Stubs/MPEG.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "                if (streamId == kMpegProgramEnd)",
    "                {",
    "                    playback.streamEnded = true;",
    "                    playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;",
    "                    flushDecoderIfEnded(playback);",
    "                    erasePssPrefix(playback, buffer.size());",
    "                    return;",
    "                }",
)
need(a, "MPEG.cpp kMpegProgramEnd handler")
s = s.replace(a, L(
    "                if (streamId == kMpegProgramEnd)",
    "                {",
    "                    playback.streamEnded = true;",
    "                    playback.cdStreamGeneration = g_mpeg_stub_state.cdStreamGeneration;",
    "                    flushDecoderIfEnded(playback);",
    "                    if (std::getenv(\"PS2X_PERF_LOG\") != nullptr) // haven-local (patch 33)",
    "                        std::fprintf(stderr, \"[haven-fmv] MPEG program end (0x000001B9), %zu decoded frames remaining\\n\", playback.decodedFrames.size());",
    "                    erasePssPrefix(playback, buffer.size());",
    "                    return;",
    "                }",
), 1)
# Patch both sceMpegDemuxPss and sceMpegDemuxPssRing to wake picture waiters when streamEnded becomes true.
old_demux_head = L(
    "        bool eofChanged = false;",
    "        bool backpressured = false;",
)
if s.count(old_demux_head) != 2:
    sys.exit("apply_runtime_patches: demux eofChanged/backpressured changed - update patch 33")
s = s.replace(old_demux_head, L(
    "        bool eofChanged = false;",
    "        bool backpressured = false;",
    "        bool streamEnded = false; // haven-local (patch 33)",
))
old_demux_tail = L(
    "            decodedCount = playback.decodedFrames.size();",
)
if s.count(old_demux_tail) != 2:
    sys.exit("apply_runtime_patches: demux decodedCount changed - update patch 33")
s = s.replace(old_demux_tail, L(
    "            decodedCount = playback.decodedFrames.size();",
    "            streamEnded = playback.streamEnded; // haven-local (patch 33)",
))
old_demux_wake = "        if (decodedCount != decodedBefore || eofChanged || currentStreamCompleted)" + nl
if s.count(old_demux_wake) != 2:
    sys.exit("apply_runtime_patches: demux wake condition changed - update patch 33")
s = s.replace(old_demux_wake,
              "        if (decodedCount != decodedBefore || eofChanged || currentStreamCompleted || streamEnded) // haven-local (patch 33)" + nl)

old_is_end = L(
    "        const bool producerEnded =",
    "            g_mpeg_stub_state.currentCdStreamEofSeen &&",
    "            playback.cdStreamGeneration == g_mpeg_stub_state.cdStreamGeneration;",
    "        const bool ended = producerEnded &&",
    "                           (playback.streamEnded || (playback.decoderFailed && playback.sawInput));",
    "        const uint64_t presentationEnd = playback.presentationEndTickQ32;",
    "        const uint64_t currentTickQ32 = runtime != nullptr",
    "                                            ? (runtime->eeScheduler().currentVSyncTick() << 32u)",
    "                                            : std::numeric_limits<uint64_t>::max();",
    "        const bool presentationComplete =",
    "            presentationEnd == std::numeric_limits<uint64_t>::max() ||",
    "            currentTickQ32 >= presentationEnd;",
)
need(old_is_end, "MPEG.cpp sceMpegIsEnd ended logic")
s = s.replace(old_is_end, L(
    "        // haven-local (patch 33): Haven reads PSS files with NuFileRead (not sceCdStRead), so",
    "        // currentCdStreamEofSeen is never set. playback.streamEnded (set on 0x000001B9 or CD EOF)",
    "        // is authoritative once decodedFrames is empty; don't hold decBs0 for presentationEndTickQ32",
    "        // (videoDecMain drains voBuf via vblankHandler after decBs0 returns).",
    "        (void)runtime;",
    "        const bool producerEnded =",
    "            g_mpeg_stub_state.currentCdStreamEofSeen &&",
    "            playback.cdStreamGeneration == g_mpeg_stub_state.cdStreamGeneration;",
    "        const bool ended = playback.streamEnded ||",
    "                           (producerEnded && playback.decoderFailed && playback.sawInput);",
    "        const bool presentationComplete = true;",
), 1)
old_is_end_ret = "        setReturnS32(ctx, (ended && playback.decodedFrames.empty() && presentationComplete) ? 1 : 0);" + nl
need(old_is_end_ret, "MPEG.cpp sceMpegIsEnd return")
s = s.replace(old_is_end_ret, L(
    "        const int32_t havenIsEndRet = (ended && playback.decodedFrames.empty() && presentationComplete) ? 1 : 0;",
    "        if (havenIsEndRet && std::getenv(\"PS2X_PERF_LOG\") != nullptr) // haven-local (patch 33)",
    "            std::fprintf(stderr, \"[haven-fmv] sceMpegIsEnd -> 1 (served %u pictures)\\n\", playback.picturesServed);",
    "        setReturnS32(ctx, havenIsEndRet);",
), 1)
wr(p, s)
changed.append("MPEG end-of-stream (sceMpegIsEnd after 0x000001B9)")

# 34. Native FMV audio (#8): bypass IOP SDRDRV.IRX / SPU2 AutoDMA during PSS cutscenes.
#     Demux private_stream_1 (0xBD) 48 kHz 16-bit LE stereo PCM straight from MPEG.cpp into a lock-free
#     ring mixed inside ps2_audio_stream.cpp's fillHostAudio(), synced to video presentation timestamps,
#     and answer Haven's ezmpeg sceSdRemote calls natively in haven_sdremote.inl.
#     PS2X_FMV_AUDIO=iop reverts to the old SDRDRV.IRX IOP path.
p = rt / "src/lib/ps2_audio_stream.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "#if !defined(PLATFORM_VITA)",
    "    void fillHostAudio(void *buffer, unsigned int frames)",
    "    {",
    "        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);",
    "        if (!ring)",
    "        {",
    "            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));",
    "            return;",
    "        }",
    "        ring->pop(static_cast<int16_t *>(buffer), frames);",
    "    }",
    "#endif",
)
need(a, "ps2_audio_stream.cpp fillHostAudio")
s = s.replace(a, L(
    "    extern \"C\" void havenFmvAudioMixInto(int16_t *out, size_t frames); // haven-local (patch 34)",
    "#if !defined(PLATFORM_VITA)",
    "    void fillHostAudio(void *buffer, unsigned int frames)",
    "    {",
    "        Spu2FrameRing *ring = g_activeRing.load(std::memory_order_acquire);",
    "        if (!ring)",
    "        {",
    "            std::memset(buffer, 0, static_cast<size_t>(frames) * 2u * sizeof(int16_t));",
    "        }",
    "        else",
    "        {",
    "            ring->pop(static_cast<int16_t *>(buffer), frames);",
    "        }",
    "        havenFmvAudioMixInto(static_cast<int16_t *>(buffer), frames); // haven-local (patch 34)",
    "    }",
    "#endif",
), 1)
a = L(
    "Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())",
    "{",
    "}",
    "",
    "Spu2AudioOutput::~Spu2AudioOutput() = default;",
)
need(a, "ps2_audio_stream.cpp Spu2AudioOutput ctor/dtor")
fmv_inl = (tools / "haven_fmv_audio.inl").read_text().replace("\r\n", "\n").replace("\n", nl)
s = s.replace(a, fmv_inl + nl + L(
    "Spu2AudioOutput::Spu2AudioOutput() : m_impl(std::make_unique<Impl>())",
    "{",
    "    g_havenActiveAudioOutput.store(this, std::memory_order_release); // haven-local (patch 34)",
    "}",
    "",
    "Spu2AudioOutput::~Spu2AudioOutput()",
    "{",
    "    Spu2AudioOutput *expected = this;",
    "    g_havenActiveAudioOutput.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel); // haven-local (patch 34)",
    "}",
), 1)
wr(p, s)

p = rt / "src/lib/Kernel/Stubs/Audio.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "extern std::atomic<uint64_t> g_havenSdRemoteCount; // haven-local (MPEG.cpp)" + nl
need(a, "Audio.cpp g_havenSdRemoteCount decl")
s = s.replace(a, a + L(
    "extern \"C\" { // haven-local (patch 34: tools/haven_fmv_audio.inl)",
    "    bool havenFmvAudioEnabled();",
    "    void havenFmvAudioSetParam(uint32_t reg, uint32_t val);",
    "    uint32_t havenFmvAudioBlockTrans(uint32_t mode, uint32_t iopBuf, uint32_t size, uint32_t startAddr);",
    "    uint32_t havenFmvAudioBlockTransStatus();",
    "}",
), 1)
wr(p, s)

p = rt / "src/lib/Kernel/Stubs/MPEG.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "std::atomic<uint64_t> g_havenSdRemoteCount{0};    // Kernel/Stubs/Audio.cpp" + nl
need(a, "MPEG.cpp g_havenSdRemoteCount")
s = s.replace(a, a + L(
    "extern \"C\" { // haven-local (patch 34: tools/haven_fmv_audio.inl)",
    "    void havenFmvAudioReset();",
    "    void havenFmvAudioPushPssPacket(const uint8_t *payload, size_t size, int64_t pts90k);",
    "    void havenFmvAudioOnVideoFrame(uint32_t frameCount, int64_t pts90k);",
    "}",
), 1)
a = L(
    "                else if (isAudioStreamId(streamId))",
    "                {",
    "                    const MpegPesHeader pes = parsePesHeader(buffer.data(), packetEnd);",
    "                    const size_t payloadStart = pes.payloadOffset;",
)
need(a, "MPEG.cpp isAudioStreamId branch")
s = s.replace(a, a + L(
    "                    if (payloadStart < packetEnd) // haven-local (patch 34)",
    "                    {",
    "                        ::havenFmvAudioPushPssPacket(buffer.data() + payloadStart, packetEnd - payloadStart, pes.pts90k);",
    "                    }",
), 1)
a = L(
    "        if (haveFrame)",
    "        {",
    "            writeDecodedFrameToGuest(rdram, imageAddr, frame);",
    "        }",
)
need(a, "MPEG.cpp sceMpegGetPicture writeDecodedFrameToGuest")
s = s.replace(a, L(
    "        if (haveFrame)",
    "        {",
    "            writeDecodedFrameToGuest(rdram, imageAddr, frame);",
    "            ::havenFmvAudioOnVideoFrame(frameCount, frame.pts90k); // haven-local (patch 34)",
    "        }",
), 1)
a = "            getPlaybackState(param_1) = makeFreshPlaybackState();" + nl
need(a, "MPEG.cpp sceMpegCreate reset")
s = s.replace(a, a + "            ::havenFmvAudioReset(); // haven-local (patch 34)" + nl, 1)
a = "            g_mpeg_stub_state.playbackByMpeg.erase(mpegAddr);" + nl
need(a, "MPEG.cpp sceMpegDelete erase")
s = s.replace(a, a + "            ::havenFmvAudioReset(); // haven-local (patch 34)" + nl, 1)
a = L(
    "        resetMpegStubStateUnlocked();",
    "        g_mpeg_stub_state.initialized = true;",
)
need(a, "MPEG.cpp sceMpegInit reset")
s = s.replace(a, L(
    "        resetMpegStubStateUnlocked();",
    "        ::havenFmvAudioReset(); // haven-local (patch 34)",
    "        g_mpeg_stub_state.initialized = true;",
), 1)
wr(p, s)
changed.append("Native FMV audio (PSS 0xBD PCM -> host audio + native sceSdRemote)")

# 35. Native PC disc reading (#10): replace emulated cdrom0: / CDVD / IOP NUSOUND2 file reads
#     with direct, O(1)-indexed native PC file reads from extracted/ backed by an LRU handle pool.
#     - tools/haven_native_disc.inl: shared index + 32-handle LRU FILE* pool + 64-bit seeking.
#     - tools/haven_disc_hook.inl: native hooks for Haven's NuSoundFOpen/Read/Seek/Close/OpenSize
#       (eliminates IOP RPCs + 60,000-iteration spin-waits + virtual ISO traversal for RWLDS.DAT,
#       DLL.DAT, FERRA/TEX*.RW3, INTRO_30.PSS, VID_NTSC.PSS, etc.).
#     - Support.h / CD.cpp: direct native lookup + cached reads + unthrottled sceCdStRead.
#     - ps2_vfs.cpp: 64-bit HostOpenFile::seek + O(1) case-insensitive cdrom0: resolution.
#     - ps2_runtime.cpp / main.cpp: PS2X_DISC_DIR override + auto-discovery of extracted/.
#     - iop_cdvd.cpp: O(1) path lookup + O(log N) LSN lookup + contiguous multi-sector reads
#       for NUSOUND2.IRX .VAG audio streaming.
#     PS2X_NATIVE_DISC=0 reverts to the old emulated CDVD / IOP NUSOUND2 path.
put(rt / "src/lib/haven_native_disc.inl", (tools / "haven_native_disc.inl").read_bytes())
put(rt / "src/haven_disc_hook.inl", (tools / "haven_disc_hook.inl").read_bytes())

# 35a. ps2_vfs.cpp: include haven_native_disc.inl, 64-bit seek, O(1) cdrom0: resolution.
p = rt / "src/lib/ps2_vfs.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "#include <utility>" + nl
need(a, "ps2_vfs.cpp include utility")
s = s.replace(a, a + '#include "haven_native_disc.inl" // haven-local (patch 35)' + nl, 1)
a = L(
    "        int64_t seek(int64_t offset, int whence) override",
    "        {",
    "            if (!m_file || offset < std::numeric_limits<long>::min() || offset > std::numeric_limits<long>::max() || std::fseek(m_file, static_cast<long>(offset), whence) != 0)",
    "                return -1;",
    "            const long position = std::ftell(m_file);",
    "            return position < 0 ? -1 : static_cast<int64_t>(position);",
    "        }",
)
need(a, "ps2_vfs.cpp HostOpenFile::seek")
s = s.replace(a, L(
    "        int64_t seek(int64_t offset, int whence) override // haven-local (patch 35: 64-bit seek)",
    "        {",
    "            if (!m_file)",
    "                return -1;",
    "#if defined(_WIN32)",
    "            if (::_fseeki64(m_file, offset, whence) != 0)",
    "                return -1;",
    "            const int64_t position = ::_ftelli64(m_file);",
    "#else",
    "            if (::fseeko(m_file, static_cast<off_t>(offset), whence) != 0)",
    "                return -1;",
    "            const int64_t position = static_cast<int64_t>(::ftello(m_file));",
    "#endif",
    "            return position < 0 ? -1 : position;",
    "        }",
), 1)
a = L(
    "    case ps2x::iop::Ps2PathDevice::Cdrom:",
    "        base = mounts.cdRoot;",
    "        break;",
)
need(a, "ps2_vfs.cpp Cdrom case")
s = s.replace(a, L(
    "    case ps2x::iop::Ps2PathDevice::Cdrom:",
    "        if (::havenNativeDiscEnabled()) // haven-local (patch 35)",
    "        {",
    "            char resolvedBuf[4096]{};",
    "            const std::string rootHint = mounts.cdRoot.string();",
    "            const std::string pathCopy(path);",
    "            if (::havenNativeDiscResolvePathC(rootHint.c_str(), pathCopy.c_str(), resolvedBuf, sizeof(resolvedBuf), nullptr, nullptr, nullptr, nullptr))",
    "            {",
    "                result = std::filesystem::path(resolvedBuf);",
    "                return true;",
    "            }",
    "        }",
    "        base = mounts.cdRoot;",
    "        break;",
), 1)
wr(p, s)

# 35b. Support.h: wire registerCdFile, readCdSectors, isResolvableCdLbn, findRegisteredCdFileForLbn
#      to the shared native PC file index + LRU handle cache when PS2X_NATIVE_DISC != 0.
p = rt / "src/lib/Kernel/Stubs/Helpers/Support.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "#include <cctype>" + nl
need(a, "Support.h include cctype")
s = s.replace(a, a + nl + L(
    'extern "C" { // haven-local (patch 35: tools/haven_native_disc.inl)',
    "    bool havenNativeDiscEnabled();",
    "    bool havenNativeDiscResolvePathC(const char *rootHintUtf8, const char *ps2Path, char *hostPathBuf, size_t hostPathBufSize, uint64_t *sizeBytesOut, uint32_t *baseLbnOut, uint32_t *sectorsOut, uint32_t *entryIdxOut);",
    "    bool havenNativeDiscFindByLbnC(uint32_t lbn, uint32_t *entryIdxOut, uint32_t *baseLbnOut, uint32_t *sectorsOut, uint64_t *sizeBytesOut, char *hostPathBuf, size_t hostPathBufSize);",
    "    bool havenNativeDiscReadLbn(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount);",
    "}",
), 1)
a = L(
    "    bool registerCdFile(const std::string &ps2Path, CdFileEntry &entryOut)",
    "    {",
)
need(a, "Support.h registerCdFile")
s = s.replace(a, a + L(
    "        if (::havenNativeDiscEnabled() && getCdImagePath().empty()) // haven-local (patch 35)",
    "        {",
    "            char hostBuf[4096]{};",
    "            uint64_t sizeBytes = 0u;",
    "            uint32_t baseLbn = 0u;",
    "            uint32_t sectors = 0u;",
    "            const std::string rootHint = getCdRootPath().string();",
    "            if (::havenNativeDiscResolvePathC(rootHint.c_str(), ps2Path.c_str(), hostBuf, sizeof(hostBuf), &sizeBytes, &baseLbn, &sectors, nullptr))",
    "            {",
    "                entryOut.hostPath = std::filesystem::path(hostBuf);",
    "                entryOut.sizeBytes = static_cast<uint32_t>(std::min<uint64_t>(sizeBytes, 0xFFFFFFFFu));",
    "                entryOut.baseLbn = baseLbn;",
    "                entryOut.sectors = sectors;",
    "                g_lastCdError = 0;",
    "                return true;",
    "            }",
    "            g_lastCdError = -1;",
    "            return false;",
    "        }",
), 1)
a = L(
    "    bool readCdSectors(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount)",
    "    {",
)
need(a, "Support.h readCdSectors")
s = s.replace(a, a + L(
    "        if (::havenNativeDiscEnabled() && getCdImagePath().empty()) // haven-local (patch 35)",
    "        {",
    "            if (::havenNativeDiscReadLbn(lbn, sectors, dst, byteCount))",
    "            {",
    "                g_lastCdError = 0;",
    "                return true;",
    "            }",
    "        }",
), 1)
a = L(
    "    bool isResolvableCdLbn(uint32_t lbn)",
    "    {",
)
need(a, "Support.h isResolvableCdLbn")
s = s.replace(a, a + L(
    "        if (::havenNativeDiscEnabled() && getCdImagePath().empty() &&",
    "            ::havenNativeDiscFindByLbnC(lbn, nullptr, nullptr, nullptr, nullptr, nullptr, 0u)) // haven-local (patch 35)",
    "        {",
    "            return true;",
    "        }",
), 1)
a = L(
    "    bool findRegisteredCdFileForLbn(uint32_t lbn, CdFileEntry &entryOut)",
    "    {",
)
need(a, "Support.h findRegisteredCdFileForLbn")
s = s.replace(a, a + L(
    "        if (::havenNativeDiscEnabled() && getCdImagePath().empty()) // haven-local (patch 35)",
    "        {",
    "            char hostBuf[4096]{};",
    "            uint32_t baseLbn = 0u;",
    "            uint32_t sectors = 0u;",
    "            uint64_t sizeBytes = 0u;",
    "            if (::havenNativeDiscFindByLbnC(lbn, nullptr, &baseLbn, &sectors, &sizeBytes, hostBuf, sizeof(hostBuf)))",
    "            {",
    "                entryOut.hostPath = std::filesystem::path(hostBuf);",
    "                entryOut.baseLbn = baseLbn;",
    "                entryOut.sectors = sectors;",
    "                entryOut.sizeBytes = static_cast<uint32_t>(std::min<uint64_t>(sizeBytes, 0xFFFFFFFFu));",
    "                return true;",
    "            }",
    "        }",
), 1)
wr(p, s)

# 35c. CD.cpp: disable artificial DVD spindle throttling in sceCdStRead when native disc is active.
p = rt / "src/lib/Kernel/Stubs/CD.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "        void updateCdStreamProduction(PS2Runtime *runtime)",
    "        {",
    "            if (!g_cdStreamTiming.active || g_cdStreamTiming.paused || runtime == nullptr)",
    "            {",
    "                return;",
    "            }",
)
need(a, "CD.cpp updateCdStreamProduction")
s = s.replace(a, a + L(
    "            if (::havenNativeDiscEnabled()) // haven-local (patch 35: unthrottled native PC reads)",
    "            {",
    "                const uint64_t effectiveCapacity = std::max<uint32_t>(1u, g_cdStreamTiming.capacitySectors);",
    "                uint64_t target = g_cdStreamTiming.consumedSectors + effectiveCapacity;",
    "                const uint64_t streamTotal = totalCdStreamSectors();",
    "                if (streamTotal != std::numeric_limits<uint64_t>::max() && target > streamTotal)",
    "                    target = streamTotal;",
    "                if (g_cdStreamTiming.producedSectors < target)",
    "                    g_cdStreamTiming.producedSectors = target;",
    "                g_cdStreamTiming.lastVSyncTick = currentCdStreamTick(runtime);",
    "                g_cdStreamTiming.productionRemainder = 0u;",
    "                return;",
    "            }",
), 1)
wr(p, s)

# 35d. ps2_runtime.cpp: propagate cdRoot updates to havenNativeDiscSetRoot and honor PS2X_DISC_DIR.
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "namespace ps2_stubs" + nl
need(a, "ps2_runtime.cpp namespace ps2_stubs")
s = s.replace(a, 'extern "C" void havenNativeDiscSetRoot(const char *rootUtf8); // haven-local (patch 35)' + nl + a, 1)
a = "    runtimeIoPaths() = normalized;" + nl
need(a, "ps2_runtime.cpp setIoPaths store")
s = s.replace(a, a + "    ::havenNativeDiscSetRoot(normalized.cdRoot.string().c_str()); // haven-local (patch 35)" + nl, 1)
a = L(
    "    if (!paths.elfDirectory.empty())",
    "    {",
    "        paths.hostRoot = paths.elfDirectory;",
    "        paths.cdRoot = paths.elfDirectory;",
    "        paths.mcRoot = paths.elfDirectory / \"mc0\";",
    "    }",
)
need(a, "ps2_runtime.cpp configureIoPathsFromElf")
s = s.replace(a, L(
    "    if (!paths.elfDirectory.empty())",
    "    {",
    "        paths.hostRoot = paths.elfDirectory;",
    "        paths.cdRoot = paths.elfDirectory;",
    "        paths.mcRoot = paths.elfDirectory / \"mc0\";",
    "    }",
    "    if (const char *discDir = std::getenv(\"PS2X_DISC_DIR\"); discDir && *discDir) // haven-local (patch 35)",
    "    {",
    "        std::error_code discEc;",
    "        const std::filesystem::path p = normalizeAbsolutePath(std::filesystem::path(discDir));",
    "        if (std::filesystem::is_directory(p, discEc) && !discEc)",
    "            paths.cdRoot = p;",
    "    }",
), 1)
wr(p, s)

# 35e. main.cpp: auto-discover extracted/SLUS_205.17 if launched without argv[1], and install
#      Haven's native NuSoundF* disc hooks.
p = rt / "src/main.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "haven_dll_hook.inl" // haven-local' + nl
need(a, "main.cpp haven_dll_hook include")
s = s.replace(a, a + '#include "haven_disc_hook.inl" // haven-local (patch 35)' + nl, 1)
a = L(
    "        if (argc >= 2 && argv[1] && argv[1][0] != '\\0')",
    "        {",
    "            std::cout << \"Using argv boot path\" << std::endl;",
    "            return std::filesystem::path(argv[1]);",
    "        }",
)
need(a, "main.cpp getExecutablePath argv check")
s = s.replace(a, a + L(
    "        { // haven-local (patch 35): auto-discover extracted/SLUS_205.17 when launched directly",
    "            std::error_code ec;",
    "            const std::filesystem::path cwd = std::filesystem::current_path(ec);",
    "            const std::filesystem::path exeDir = (argc >= 1 && argv[0] && argv[0][0] != '\\0')",
    "                ? std::filesystem::absolute(std::filesystem::path(argv[0]), ec).parent_path()",
    "                : cwd;",
    "            std::vector<std::filesystem::path> candidates;",
    "            if (const char *discDir = std::getenv(\"PS2X_DISC_DIR\"); discDir && *discDir)",
    "                candidates.push_back(std::filesystem::path(discDir) / \"SLUS_205.17\");",
    "            candidates.push_back(exeDir / \"..\" / \"extracted\" / \"SLUS_205.17\");",
    "            candidates.push_back(exeDir / \"extracted\" / \"SLUS_205.17\");",
    "            candidates.push_back(cwd / \"extracted\" / \"SLUS_205.17\");",
    "            for (const auto &cand : candidates)",
    "            {",
    "                ec.clear();",
    "                if (std::filesystem::is_regular_file(cand, ec) && !ec)",
    "                {",
    "                    const auto norm = std::filesystem::absolute(cand, ec).lexically_normal();",
    "                    std::cout << \"Using auto-discovered boot ELF: \" << norm.string() << std::endl;",
    "                    return norm;",
    "                }",
    "            }",
    "        }",
), 1)
a = "        havenInstallDllHook(runtime); // haven-local" + nl
need(a, "main.cpp havenInstallDllHook call")
s = s.replace(a, a + "        havenInstallDiscHooks(runtime); // haven-local (patch 35)" + nl, 1)
wr(p, s)

# 35f. iop_cdvd.cpp: fast O(1) path map, O(log N) LSN binary search, and contiguous multi-sector
#      reads for NUSOUND2.IRX audio streaming (eliminates per-sector 2KB loop & linear scan).
p = rt.parent / "ps2xIOP/src/emulator/imports/iop_cdvd.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "            nodes.clear();",
    "            metadataSectors.clear();",
    "            imageHandle = 0u;",
)
need(a, "iop_cdvd.cpp reset")
s = s.replace(a, L(
    "            nodes.clear();",
    "            nodesByPath.clear(); // haven-local (patch 35)",
    "            fileNodesSorted.clear(); // haven-local (patch 35)",
    "            metadataSectors.clear();",
    "            imageHandle = 0u;",
), 1)
a = L(
    "            virtualIsoValid = true;",
    "            return true;",
    "        }",
)
need(a, "iop_cdvd.cpp buildVirtualIso tail")
s = s.replace(a, L(
    "            // haven-local (patch 35): build O(1) path map and O(log N) LSN table for fast IOP reads.",
    "            nodesByPath.clear();",
    "            fileNodesSorted.clear();",
    "            nodesByPath.reserve(nodes.size() * 2u + 16u);",
    "            for (size_t i = 0u; i < nodes.size(); ++i)",
    "            {",
    "                if (!nodes[i].directory)",
    "                    fileNodesSorted.push_back(i);",
    "                std::string full;",
    "                size_t cur = i;",
    "                while (cur != 0u)",
    "                {",
    "                    const std::string comp = normalizedIsoComponent(nodes[cur].identifier);",
    "                    full = full.empty() ? comp : (comp + \"/\" + full);",
    "                    cur = nodes[cur].parent;",
    "                }",
    "                nodesByPath.emplace(std::move(full), i);",
    "            }",
    "            std::sort(fileNodesSorted.begin(), fileNodesSorted.end(),",
    "                      [&](size_t a, size_t b) { return nodes[a].lsn < nodes[b].lsn; });",
    "            virtualIsoValid = true;",
    "            return true;",
    "        }",
), 1)
a = L(
    "        IsoNode *findVirtualIsoNode(std::string_view guestPath)",
    "        {",
    "            if (!buildVirtualIso())",
    "                return nullptr;",
    "",
    "            const ParsedPs2Path parsed = parsePs2Path(guestPath);",
    "            if (!parsed || parsed.device != Ps2PathDevice::Cdrom)",
    "                return nullptr;",
)
need(a, "iop_cdvd.cpp findVirtualIsoNode")
s = s.replace(a, a + L(
    "            // haven-local (patch 35): O(1) hash lookup for normalized ISO path.",
    "            if (!nodesByPath.empty())",
    "            {",
    "                std::string key;",
    "                key.reserve(parsed.path.size());",
    "                size_t b = 0u;",
    "                bool okKey = true;",
    "                while (b <= parsed.path.size())",
    "                {",
    "                    const size_t e = parsed.path.find('/', b);",
    "                    const size_t len = (e == std::string::npos) ? parsed.path.size() - b : e - b;",
    "                    const std::string_view comp(parsed.path.data() + b, len);",
    "                    b = (e == std::string::npos) ? parsed.path.size() + 1u : e + 1u;",
    "                    if (comp.empty() || comp == \".\") continue;",
    "                    if (comp == \"..\") { okKey = false; break; }",
    "                    if (!key.empty()) key.push_back('/');",
    "                    key += normalizedIsoComponent(comp);",
    "                }",
    "                if (okKey)",
    "                {",
    "                    auto it = nodesByPath.find(key);",
    "                    return it == nodesByPath.end() ? nullptr : &nodes[it->second];",
    "                }",
    "                return nullptr;",
    "            }",
), 1)
a = L(
    "        IsoNode *fileForSector(uint32_t lsn)",
    "        {",
    "            for (IsoNode &node : nodes)",
    "            {",
    "                if (!node.directory && lsn >= node.lsn && lsn < node.lsn + node.sectors)",
    "                    return &node;",
    "            }",
    "            return nullptr;",
    "        }",
)
need(a, "iop_cdvd.cpp fileForSector")
s = s.replace(a, L(
    "        IsoNode *fileForSector(uint32_t lsn) // haven-local (patch 35: O(log N) lookup)",
    "        {",
    "            if (!fileNodesSorted.empty())",
    "            {",
    "                auto it = std::upper_bound(",
    "                    fileNodesSorted.begin(), fileNodesSorted.end(), lsn,",
    "                    [&](uint32_t target, size_t idx) { return target < nodes[idx].lsn; });",
    "                if (it != fileNodesSorted.begin())",
    "                {",
    "                    --it;",
    "                    IsoNode &node = nodes[*it];",
    "                    if (lsn >= node.lsn && lsn < node.lsn + node.sectors)",
    "                        return &node;",
    "                }",
    "                return nullptr;",
    "            }",
    "            for (IsoNode &node : nodes)",
    "            {",
    "                if (!node.directory && lsn >= node.lsn && lsn < node.lsn + node.sectors)",
    "                    return &node;",
    "            }",
    "            return nullptr;",
    "        }",
), 1)
a = L(
    "            if (!read && buildVirtualIso())",
    "            {",
    "                read = true;",
    "                for (uint32_t sector = 0u; sector < sectors; ++sector)",
    "                {",
    "                    if (!readVirtualSector(lsn + sector, bytes.data() + static_cast<size_t>(sector) * kSectorSize))",
    "                    {",
    "                        read = false;",
    "                        break;",
    "                    }",
    "                }",
    "            }",
)
need(a, "iop_cdvd.cpp readSectors loop")
s = s.replace(a, L(
    "            if (!read && buildVirtualIso()) // haven-local (patch 35: contiguous multi-sector native read)",
    "            {",
    "                read = true;",
    "                uint32_t sector = 0u;",
    "                while (sector < sectors)",
    "                {",
    "                    const uint32_t curLsn = lsn + sector;",
    "                    IsoNode *node = (metadataSectors.find(curLsn) == metadataSectors.end()) ? fileForSector(curLsn) : nullptr;",
    "                    if (node != nullptr)",
    "                    {",
    "                        const uint32_t nodeEnd = node->lsn + node->sectors;",
    "                        const uint32_t runSectors = std::min<uint32_t>(sectors - sector, nodeEnd - curLsn);",
    "                        if (node->handle == 0u)",
    "                            node->handle = host.openHostFile(node->hostPath.string());",
    "                        if (node->handle == 0u)",
    "                        {",
    "                            read = false;",
    "                            break;",
    "                        }",
    "                        const uint64_t offset = static_cast<uint64_t>(curLsn - node->lsn) * kSectorSize;",
    "                        const uint64_t runBytes = static_cast<uint64_t>(runSectors) * kSectorSize;",
    "                        const uint64_t avail = offset < node->size ? static_cast<uint64_t>(node->size) - offset : 0u;",
    "                        const size_t wanted = static_cast<size_t>(std::min<uint64_t>(runBytes, avail));",
    "                        size_t got = 0u;",
    "                        if (wanted > 0u && (!host.readHostFile(node->handle, offset, bytes.data() + static_cast<size_t>(sector) * kSectorSize, wanted, got) || got != wanted))",
    "                        {",
    "                            read = false;",
    "                            break;",
    "                        }",
    "                        sector += runSectors;",
    "                        continue;",
    "                    }",
    "                    if (!readVirtualSector(curLsn, bytes.data() + static_cast<size_t>(sector) * kSectorSize))",
    "                    {",
    "                        read = false;",
    "                        break;",
    "                    }",
    "                    ++sector;",
    "                }",
    "            }",
), 1)
a = "        std::vector<IsoNode> nodes;" + nl
need(a, "iop_cdvd.cpp nodes member")
s = s.replace(a, a +
              "        std::unordered_map<std::string, size_t> nodesByPath; // haven-local (patch 35)" + nl +
              "        std::vector<size_t> fileNodesSorted; // haven-local (patch 35)" + nl, 1)
wr(p, s)
changed.append("Native PC disc reading (#10: direct extracted/ I/O + NuSoundF* hooks + fast IOP CDVD)")

# 36. Native PC memory cards (#11):
#     - tools/haven_native_mc.inl: native PC save directory resolution (<game_root>/saves/mc0 or
#       PS2X_SAVE_DIR), one-time migration from extracted/mc0, Unicode _wfopen, atomic file replacement,
#       MCMAN/MCSERV IRX detection, and PS2X_NATIVE_MC=0 / PS2X_MC_TRACE=1 toggles.
#     - MemoryCard.cpp:
#       * Fix CRITICAL SCE_CREAT (0x0200) without SCE_WRONLY/SCE_RDWR bug (Haven opens icon.sys,
#         null.ico, BASLUS-20517, and hs00..hs03 with flags=0x0200).
#       * Fix CRITICAL sceMcGetDir("/BASLUS-20517") bug (return 1 entry matching the directory itself
#         rather than listing "." and ".." which returned 2 and broke Haven's bne $v0, 1 check).
#       * Add atomic save writes (.haven_mc_tmp -> MoveFileExW/rename on sceMcClose).
#       * Support sceMcGetDir mode==1 continuation cursor and case-insensitive wildcard matching.
#       * Silence per-frame [MC] GetInfo/Sync/GetDir/Chdir log spam unless PS2X_MC_TRACE=1.
#     - ps2_runtime.cpp: route default mcRoot to <game_root>/saves/mc0 (or PS2X_SAVE_DIR) when
#       PS2X_NATIVE_MC != 0.
#     - Kernel/Syscalls/RPC.cpp: bypass loading MCMAN.IRX / MCSERV.IRX on the emulated IOP when
#       PS2X_NATIVE_MC != 0 (return synthetic positive module IDs immediately).
#     - ps2xIOP/src/emulator/iop_emulator.cpp: skip attaching raw 8 MB mc0.ps2 virtual card image
#       when PS2X_NATIVE_MC != 0.
put(rt / "src/lib/haven_native_mc.inl", (tools / "haven_native_mc.inl").read_bytes())

# 36a. MemoryCard.cpp
p = rt / "src/lib/Kernel/Stubs/MemoryCard.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "MemoryCard.h"' + nl
need(a, "MemoryCard.cpp include MemoryCard.h")
s = s.replace(a, a + '#include "../../haven_native_mc.inl" // haven-local (patch 36)' + nl +
              "void (*g_havenSaveFileClosed)(uint8_t *rdram, const std::filesystem::path &file, bool written) = nullptr;" + nl, 1)

a = L(
    "        struct McOpenFile",
    "        {",
    "            FILE *file = nullptr;",
    "            int32_t port = 0;",
    "            std::filesystem::path hostPath;",
    "        };",
    "",
    "        struct McPortState",
    "        {",
    "            std::string currentDir = \"/\";",
    "            bool formatted = true;",
    "        };",
)
need(a, "MemoryCard.cpp McOpenFile/McPortState")
s = s.replace(a, L(
    "        struct McOpenFile",
    "        {",
    "            FILE *file = nullptr;",
    "            int32_t port = 0;",
    "            std::filesystem::path hostPath;",
    "            std::filesystem::path atomicTempPath; // haven-local (patch 36: atomic save write)",
    "        };",
    "",
    "        struct McPortState",
    "        {",
    "            std::string currentDir = \"/\";",
    "            bool formatted = true;",
    "            std::vector<SceMcTblGetDir> lastGetDirEntries; // haven-local (patch 36: mode=1 cursor)",
    "            size_t lastGetDirCursor = 0u;",
    "        };",
), 1)

a = L(
    "                if (patternPos < pattern.size() &&",
    "                    (pattern[patternPos] == '?' || pattern[patternPos] == value[valuePos]))",
)
need(a, "MemoryCard.cpp wildcardMatch char compare")
s = s.replace(a, L(
    "                if (patternPos < pattern.size() &&",
    "                    (pattern[patternPos] == '?' ||",
    "                     std::tolower(static_cast<unsigned char>(pattern[patternPos])) ==",
    "                         std::tolower(static_cast<unsigned char>(value[valuePos])))) // haven-local (patch 36: case-insensitive)",
), 1)

a = L(
    "        void closeMcFilesLocked()",
    "        {",
    "            for (auto &[fd, openFile] : g_mcFiles)",
    "            {",
    "                if (openFile.file)",
    "                {",
    "                    std::fclose(openFile.file);",
    "                    openFile.file = nullptr;",
    "                }",
    "            }",
    "            g_mcFiles.clear();",
    "        }",
    "",
    "        void closeMcFilesForPortLocked(int32_t port)",
    "        {",
    "            for (auto it = g_mcFiles.begin(); it != g_mcFiles.end();)",
    "            {",
    "                if (it->second.port == port)",
    "                {",
    "                    if (it->second.file)",
    "                    {",
    "                        std::fclose(it->second.file);",
    "                    }",
    "                    it = g_mcFiles.erase(it);",
    "                }",
    "                else",
    "                {",
    "                    ++it;",
    "                }",
    "            }",
    "        }",
    "",
    "        int32_t allocateMcFdLocked(FILE *file, int32_t port, const std::filesystem::path &hostPath)",
    "        {",
    "            if (!file)",
    "            {",
    "                return kMcResultDeniedPermit;",
    "            }",
    "            if (g_mcFiles.size() >= kMcMaxOpenFiles)",
    "            {",
    "                return kMcResultUpLimitHandle;",
    "            }",
    "",
    "            for (int attempt = 0; attempt < 0x10000; ++attempt)",
    "            {",
    "                if (g_mcNextFd <= 0)",
    "                {",
    "                    g_mcNextFd = 1;",
    "                }",
    "",
    "                const int32_t fd = g_mcNextFd++;",
    "                if (g_mcFiles.find(fd) != g_mcFiles.end())",
    "                {",
    "                    continue;",
    "                }",
    "",
    "                g_mcFiles.emplace(fd, McOpenFile{file, port, hostPath});",
    "                return fd;",
    "            }",
    "",
    "            return kMcResultUpLimitHandle;",
    "        }",
    "",
    "        FILE *openMcHostFile(const std::filesystem::path &hostPath, uint32_t flags)",
    "        {",
    "            const uint32_t access = flags & PS2_FIO_O_RDWR;",
    "            const bool read = (access == PS2_FIO_O_RDONLY) || (access == PS2_FIO_O_RDWR);",
    "            const bool write = (access == PS2_FIO_O_WRONLY) || (access == PS2_FIO_O_RDWR);",
    "            const bool append = (flags & PS2_FIO_O_APPEND) != 0u;",
    "            const bool create = (flags & PS2_FIO_O_CREAT) != 0u;",
    "            const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0u;",
    "",
    "            std::error_code ec;",
    "            const bool exists = std::filesystem::exists(hostPath, ec) && !ec;",
    "",
    "            const char *mode = \"rb\";",
    "            if (read && write)",
    "            {",
    "                if (append)",
    "                {",
    "                    mode = exists ? \"a+b\" : \"w+b\";",
    "                }",
    "                else if (truncate || (create && !exists))",
    "                {",
    "                    mode = \"w+b\";",
    "                }",
    "                else",
    "                {",
    "                    mode = \"r+b\";",
    "                }",
    "            }",
    "            else if (write)",
    "            {",
    "                if (append)",
    "                {",
    "                    mode = exists ? \"ab\" : \"wb\";",
    "                }",
    "                else if (truncate || (create && !exists))",
    "                {",
    "                    mode = \"wb\";",
    "                }",
    "                else",
    "                {",
    "                    mode = \"r+b\";",
    "                }",
    "            }",
    "",
    "            return std::fopen(hostPath.string().c_str(), mode);",
    "        }",
)
need(a, "MemoryCard.cpp close/alloc/openMcHostFile")
s = s.replace(a, L(
    "        void closeMcFilesLocked()",
    "        {",
    "            for (auto &[fd, openFile] : g_mcFiles)",
    "            {",
    "                if (openFile.file)",
    "                {",
    "                    std::fclose(openFile.file);",
    "                    openFile.file = nullptr;",
    "                }",
    "                if (!openFile.atomicTempPath.empty()) // haven-local (patch 36)",
    "                {",
    "                    std::error_code ec;",
    "                    std::filesystem::remove(openFile.atomicTempPath, ec);",
    "                }",
    "            }",
    "            g_mcFiles.clear();",
    "        }",
    "",
    "        void closeMcFilesForPortLocked(int32_t port)",
    "        {",
    "            for (auto it = g_mcFiles.begin(); it != g_mcFiles.end();)",
    "            {",
    "                if (it->second.port == port)",
    "                {",
    "                    if (it->second.file)",
    "                    {",
    "                        std::fclose(it->second.file);",
    "                    }",
    "                    if (!it->second.atomicTempPath.empty()) // haven-local (patch 36)",
    "                    {",
    "                        std::error_code ec;",
    "                        std::filesystem::remove(it->second.atomicTempPath, ec);",
    "                    }",
    "                    it = g_mcFiles.erase(it);",
    "                }",
    "                else",
    "                {",
    "                    ++it;",
    "                }",
    "            }",
    "        }",
    "",
    "        int32_t allocateMcFdLocked(FILE *file,",
    "                                   int32_t port,",
    "                                   const std::filesystem::path &hostPath,",
    "                                   const std::filesystem::path &atomicTempPath = {})",
    "        {",
    "            if (!file)",
    "            {",
    "                return kMcResultDeniedPermit;",
    "            }",
    "            if (g_mcFiles.size() >= kMcMaxOpenFiles)",
    "            {",
    "                return kMcResultUpLimitHandle;",
    "            }",
    "",
    "            for (int attempt = 0; attempt < 0x10000; ++attempt)",
    "            {",
    "                if (g_mcNextFd <= 0)",
    "                {",
    "                    g_mcNextFd = 1;",
    "                }",
    "",
    "                const int32_t fd = g_mcNextFd++;",
    "                if (g_mcFiles.find(fd) != g_mcFiles.end())",
    "                {",
    "                    continue;",
    "                }",
    "",
    "                g_mcFiles.emplace(fd, McOpenFile{file, port, hostPath, atomicTempPath});",
    "                return fd;",
    "            }",
    "",
    "            return kMcResultUpLimitHandle;",
    "        }",
    "",
    "        FILE *openMcHostFile(const std::filesystem::path &hostPath,",
    "                             uint32_t flags,",
    "                             std::filesystem::path &atomicTempPathOut) // haven-local (patch 36)",
    "        {",
    "            atomicTempPathOut.clear();",
    "            const uint32_t access = flags & PS2_FIO_O_RDWR;",
    "            const bool explicitRead = (access == PS2_FIO_O_RDONLY) || (access == PS2_FIO_O_RDWR);",
    "            const bool explicitWrite = (access == PS2_FIO_O_WRONLY) || (access == PS2_FIO_O_RDWR);",
    "            const bool append = (flags & PS2_FIO_O_APPEND) != 0u;",
    "            const bool create = (flags & PS2_FIO_O_CREAT) != 0u;",
    "            const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0u;",
    "            // On PS2 libmc/MCMAN, SCE_CREAT (0x0200) alone implies write+create+truncate.",
    "            const bool write = explicitWrite || create || truncate || append;",
    "            const bool read = explicitRead || (create && !explicitWrite);",
    "",
    "            std::error_code ec;",
    "            const bool exists = std::filesystem::exists(hostPath, ec) && !ec;",
    "",
    "            if (write && !append && (create || truncate || !exists))",
    "            {",
    "                static std::atomic<uint64_t> s_tmpSeq{1u};",
    "                const uint64_t seq = s_tmpSeq.fetch_add(1u, std::memory_order_relaxed);",
    "                std::filesystem::path tmpPath = hostPath;",
    "                tmpPath += \".\" + std::to_string(seq) + \".haven_mc_tmp\";",
    "                FILE *f = haven_mc::fopenPath(tmpPath, \"w+b\");",
    "                if (f)",
    "                {",
    "                    atomicTempPathOut = std::move(tmpPath);",
    "                }",
    "                return f;",
    "            }",
    "",
    "            const char *mode = \"rb\";",
    "            if (read && write)",
    "            {",
    "                mode = append ? (exists ? \"a+b\" : \"w+b\") : \"r+b\";",
    "            }",
    "            else if (write)",
    "            {",
    "                mode = append ? (exists ? \"ab\" : \"wb\") : \"r+b\";",
    "            }",
    "",
    "            return haven_mc::fopenPath(hostPath, mode);",
    "        }",
), 1)

a = L(
    "        RUNTIME_LOG(\"[MC] Chdir port=\" << port << \" '\" << requestedDir",
    "                                       << \"' -> result=\" << result << \" cwd='\" << currentDir << \"'\");",
)
need(a, "MemoryCard.cpp Chdir log")
s = s.replace(a, L(
    "        if (::havenNativeMcTraceEnabled()) // haven-local (patch 36)",
    "            RUNTIME_LOG(\"[MC] Chdir port=\" << port << \" '\" << requestedDir",
    "                                           << \"' -> result=\" << result << \" cwd='\" << currentDir << \"'\" << std::endl);",
), 1)

a = L(
    "            if (it != g_mcFiles.end())",
    "            {",
    "                if (!it->second.file || std::fclose(it->second.file) == 0)",
    "                {",
    "                    result = kMcResultSucceed;",
    "                }",
    "                g_mcFiles.erase(it);",
    "            }",
)
need(a, "MemoryCard.cpp sceMcClose")
s = s.replace(a, L(
    "            if (it != g_mcFiles.end()) // haven-local (patch 36: atomic commit on close)",
    "            {",
    "                bool ok = true;",
    "                if (it->second.file)",
    "                {",
    "                    if (std::fflush(it->second.file) != 0 || std::ferror(it->second.file))",
    "                        ok = false;",
    "                    if (std::fclose(it->second.file) != 0)",
    "                        ok = false;",
    "                    it->second.file = nullptr;",
    "                }",
    "                if (!it->second.atomicTempPath.empty())",
    "                {",
    "                    if (ok)",
    "                    {",
    "                        ok = haven_mc::atomicReplaceFile(it->second.atomicTempPath, it->second.hostPath);",
    "                    }",
    "                    if (!ok)",
    "                    {",
    "                        std::error_code rmEc;",
    "                        std::filesystem::remove(it->second.atomicTempPath, rmEc);",
    "                    }",
    "                }",
    "                result = ok ? kMcResultSucceed : kMcResultDeniedPermit;",
    "                if (ok && ::g_havenSaveFileClosed) // haven-local: exact-spot saves (haven_exact_save.inl)",
    "                    ::g_havenSaveFileClosed(rdram, it->second.hostPath, !it->second.atomicTempPath.empty());",
    "                g_mcFiles.erase(it);",
    "            }",
), 1)

a = L(
    "            for (McPortState &state : g_mcPorts)",
    "            {",
    "                state.currentDir = \"/\";",
    "            }",
)
need(a, "MemoryCard.cpp sceMcEnd reset")
s = s.replace(a, L(
    "            for (McPortState &state : g_mcPorts)",
    "            {",
    "                state.currentDir = \"/\";",
    "                state.lastGetDirEntries.clear(); // haven-local (patch 36)",
    "                state.lastGetDirCursor = 0u;",
    "            }",
), 1)

a = L(
    "                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                    state.currentDir = \"/\";",
    "                    state.formatted = true;",
    "                    result = kMcResultSucceed;",
)
need(a, "MemoryCard.cpp sceMcFormat reset")
s = s.replace(a, L(
    "                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                    state.currentDir = \"/\";",
    "                    state.formatted = true;",
    "                    state.lastGetDirEntries.clear(); // haven-local (patch 36)",
    "                    state.lastGetDirCursor = 0u;",
    "                    result = kMcResultSucceed;",
), 1)

a = L(
    "        const std::string rawPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);",
    "        const int32_t maxEntries = static_cast<int32_t>(getRegU32(ctx, 8));",
    "        const uint32_t tableAddr = getRegU32(ctx, 9);",
    "",
    "        std::vector<SceMcTblGetDir> entries;",
    "        int32_t result = kMcResultNoEntry;",
    "        {",
    "            std::lock_guard<std::mutex> lock(g_mcStateMutex);",
    "            if (isValidMcPortSlot(port, slot))",
    "            {",
    "                McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                if (!state.formatted)",
    "                {",
    "                    result = kMcResultNoFormat;",
    "                }",
    "                else",
    "                {",
    "                    ensureMcRootExists(port);",
    "                    const std::string guestQuery =",
    "                        normalizeGuestMcPathLocked(port, rawPath.empty() ? \".\" : rawPath);",
    "                    const bool hasWildcard =",
    "                        guestQuery.find('*') != std::string::npos || guestQuery.find('?') != std::string::npos;",
    "",
    "                    const std::filesystem::path queryRel =",
    "                        (guestQuery.size() > 1u) ? std::filesystem::path(guestQuery.substr(1)) : std::filesystem::path{};",
    "",
    "                    std::filesystem::path parentRel;",
    "                    std::string pattern;",
    "                    if (hasWildcard)",
    "                    {",
    "                        parentRel = queryRel.parent_path();",
    "                        pattern = queryRel.filename().string();",
    "                    }",
    "                    else",
    "                    {",
    "                        const std::filesystem::path queryHostPath = guestMcPathToHostPath(port, guestQuery);",
    "                        std::error_code queryEc;",
    "                        if (std::filesystem::exists(queryHostPath, queryEc) && !queryEc &&",
    "                            std::filesystem::is_directory(queryHostPath, queryEc))",
    "                        {",
    "                            parentRel = queryRel;",
    "                            pattern = \"*\";",
    "                        }",
    "                        else",
    "                        {",
    "                            parentRel = queryRel.parent_path();",
    "                            pattern = queryRel.filename().string();",
    "                        }",
    "                    }",
    "",
    "                    if (pattern.empty())",
    "                    {",
    "                        pattern = \"*\";",
    "                    }",
    "",
    "                    std::filesystem::path hostDir = getMcRootPath(port);",
    "                    if (!parentRel.empty())",
    "                    {",
    "                        hostDir /= parentRel;",
    "                    }",
    "                    hostDir = hostDir.lexically_normal();",
    "",
    "                    std::error_code ec;",
    "                    if (std::filesystem::exists(hostDir, ec) && !ec &&",
    "                        std::filesystem::is_directory(hostDir, ec))",
    "                    {",
    "                        const std::time_t now = std::time(nullptr);",
    "                        auto appendSpecial = [&](const std::string &name)",
    "                        {",
    "                            if (!wildcardMatch(pattern, name))",
    "                            {",
    "                                return;",
    "                            }",
    "                            SceMcTblGetDir entry{};",
    "                            fillMcDirTableEntry(entry, name, true, 0u, now);",
    "                            entries.push_back(entry);",
    "                        };",
    "",
    "                        appendSpecial(\".\");",
    "                        appendSpecial(\"..\");",
    "",
    "                        std::vector<std::filesystem::directory_entry> dirEntries;",
    "                        for (const auto &entry : std::filesystem::directory_iterator(",
    "                                 hostDir, std::filesystem::directory_options::skip_permission_denied, ec))",
    "                        {",
    "                            if (ec)",
    "                            {",
    "                                break;",
    "                            }",
    "                            dirEntries.push_back(entry);",
    "                        }",
    "",
    "                        std::sort(dirEntries.begin(), dirEntries.end(),",
    "                                  [](const std::filesystem::directory_entry &lhs,",
    "                                     const std::filesystem::directory_entry &rhs)",
    "                                  {",
    "                                      return toLowerAscii(lhs.path().filename().string()) <",
    "                                             toLowerAscii(rhs.path().filename().string());",
    "                                  });",
    "",
    "                        for (const auto &entry : dirEntries)",
    "                        {",
    "                            const std::string name = entry.path().filename().string();",
    "                            if (!wildcardMatch(pattern, name))",
    "                            {",
    "                                continue;",
    "                            }",
    "",
    "                            std::error_code entryEc;",
    "                            const bool isDirectory = entry.is_directory(entryEc) && !entryEc;",
    "                            const uint32_t sizeBytes =",
    "                                isDirectory ? 0u : static_cast<uint32_t>(entry.file_size(entryEc));",
    "                            entryEc.clear();",
    "                            const std::time_t modifiedTime = fileTimeToTimeTMc(entry.last_write_time(entryEc));",
    "                            SceMcTblGetDir tableEntry{};",
    "                            fillMcDirTableEntry(tableEntry,",
    "                                                name,",
    "                                                isDirectory,",
    "                                                sizeBytes,",
    "                                                entryEc ? now : modifiedTime);",
    "                            entries.push_back(tableEntry);",
    "                        }",
    "",
    "                        const size_t entryCount =",
    "                            std::min(entries.size(), maxEntries > 0 ? static_cast<size_t>(maxEntries) : 0u);",
    "                        if (entryCount == 0u || tableAddr == 0u)",
    "                        {",
    "                            result = static_cast<int32_t>(entryCount);",
    "                        }",
    "                        else if (uint8_t *dst = getMemPtr(rdram, tableAddr))",
    "                        {",
    "                            std::memcpy(dst, entries.data(), entryCount * sizeof(SceMcTblGetDir));",
    "                            result = static_cast<int32_t>(entryCount);",
    "                        }",
    "                        else",
    "                        {",
    "                            result = kMcResultDeniedPermit;",
    "                        }",
    "                    }",
    "                }",
    "            }",
    "",
    "            setMcCommandResultLocked(kMcCmdGetDir, result);",
    "        }",
    "        RUNTIME_LOG(\"[MC] GetDir port=\" << port << \" '\" << rawPath",
    "                                        << \"' maxent=\" << maxEntries << \" -> result=\" << result);",
)
need(a, "MemoryCard.cpp sceMcGetDir body")
s = s.replace(a, L(
    "        const std::string rawPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);",
    "        const int32_t mode = static_cast<int32_t>(getRegU32(ctx, 7)); // haven-local (patch 36)",
    "        const int32_t maxEntries = static_cast<int32_t>(getRegU32(ctx, 8));",
    "        const uint32_t tableAddr = getRegU32(ctx, 9);",
    "",
    "        int32_t result = kMcResultNoEntry;",
    "        {",
    "            std::lock_guard<std::mutex> lock(g_mcStateMutex);",
    "            if (isValidMcPortSlot(port, slot))",
    "            {",
    "                McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                if (!state.formatted)",
    "                {",
    "                    result = kMcResultNoFormat;",
    "                }",
    "                else if (mode != 0)",
    "                {",
    "                    const size_t remaining =",
    "                        (state.lastGetDirCursor < state.lastGetDirEntries.size())",
    "                            ? (state.lastGetDirEntries.size() - state.lastGetDirCursor)",
    "                            : 0u;",
    "                    const size_t entryCount =",
    "                        std::min(remaining, maxEntries > 0 ? static_cast<size_t>(maxEntries) : 0u);",
    "                    if (entryCount == 0u || tableAddr == 0u)",
    "                    {",
    "                        state.lastGetDirCursor += entryCount;",
    "                        result = static_cast<int32_t>(entryCount);",
    "                    }",
    "                    else if (uint8_t *dst = getMemPtr(rdram, tableAddr))",
    "                    {",
    "                        std::memcpy(dst,",
    "                                    state.lastGetDirEntries.data() + state.lastGetDirCursor,",
    "                                    entryCount * sizeof(SceMcTblGetDir));",
    "                        state.lastGetDirCursor += entryCount;",
    "                        result = static_cast<int32_t>(entryCount);",
    "                    }",
    "                    else",
    "                    {",
    "                        result = kMcResultDeniedPermit;",
    "                    }",
    "                }",
    "                else",
    "                {",
    "                    state.lastGetDirEntries.clear();",
    "                    state.lastGetDirCursor = 0u;",
    "                    ensureMcRootExists(port);",
    "                    const std::string guestQuery =",
    "                        normalizeGuestMcPathLocked(port, rawPath.empty() ? \".\" : rawPath);",
    "                    const bool hasWildcard =",
    "                        guestQuery.find('*') != std::string::npos || guestQuery.find('?') != std::string::npos;",
    "                    const bool trailingSlash =",
    "                        !rawPath.empty() && (rawPath.back() == '/' || rawPath.back() == '\\\\');",
    "                    const bool listDirectoryContents = rawPath.empty() || trailingSlash || guestQuery == \"/\";",
    "",
    "                    const std::filesystem::path queryRel =",
    "                        (guestQuery.size() > 1u) ? std::filesystem::path(guestQuery.substr(1)) : std::filesystem::path{};",
    "",
    "                    // On PS2 MCMAN, sceMcGetDir(\"/BASLUS-20517\") without wildcard or trailing slash",
    "                    // matches the single directory entry \"BASLUS-20517\" inside \"/\" (result == 1),",
    "                    // NOT its contents. Listing contents requires \"/*\", \"/\", or trailing slash.",
    "                    std::filesystem::path parentRel;",
    "                    std::string pattern;",
    "                    if (hasWildcard || !listDirectoryContents)",
    "                    {",
    "                        parentRel = queryRel.parent_path();",
    "                        pattern = queryRel.filename().string();",
    "                    }",
    "                    else",
    "                    {",
    "                        parentRel = queryRel;",
    "                        pattern = \"*\";",
    "                    }",
    "",
    "                    if (pattern.empty())",
    "                    {",
    "                        pattern = \"*\";",
    "                    }",
    "",
    "                    std::filesystem::path hostDir = getMcRootPath(port);",
    "                    if (!parentRel.empty())",
    "                    {",
    "                        hostDir /= parentRel;",
    "                    }",
    "                    hostDir = hostDir.lexically_normal();",
    "",
    "                    std::error_code ec;",
    "                    if (std::filesystem::exists(hostDir, ec) && !ec &&",
    "                        std::filesystem::is_directory(hostDir, ec))",
    "                    {",
    "                        std::vector<SceMcTblGetDir> entries;",
    "                        const std::time_t now = std::time(nullptr);",
    "                        auto appendSpecial = [&](const std::string &name)",
    "                        {",
    "                            if (!wildcardMatch(pattern, name))",
    "                            {",
    "                                return;",
    "                            }",
    "                            SceMcTblGetDir entry{};",
    "                            fillMcDirTableEntry(entry, name, true, 0u, now);",
    "                            entries.push_back(entry);",
    "                        };",
    "",
    "                        appendSpecial(\".\");",
    "                        appendSpecial(\"..\");",
    "",
    "                        std::vector<std::filesystem::directory_entry> dirEntries;",
    "                        for (const auto &entry : std::filesystem::directory_iterator(",
    "                                 hostDir, std::filesystem::directory_options::skip_permission_denied, ec))",
    "                        {",
    "                            if (ec)",
    "                            {",
    "                                break;",
    "                            }",
    "                            dirEntries.push_back(entry);",
    "                        }",
    "",
    "                        std::sort(dirEntries.begin(), dirEntries.end(),",
    "                                  [](const std::filesystem::directory_entry &lhs,",
    "                                     const std::filesystem::directory_entry &rhs)",
    "                                  {",
    "                                      return toLowerAscii(lhs.path().filename().string()) <",
    "                                             toLowerAscii(rhs.path().filename().string());",
    "                                  });",
    "",
    "                        for (const auto &entry : dirEntries)",
    "                        {",
    "                            const std::string name = entry.path().filename().string();",
    "                            if (haven_mc::isTempSaveArtifact(name) || !wildcardMatch(pattern, name))",
    "                            {",
    "                                continue;",
    "                            }",
    "",
    "                            std::error_code entryEc;",
    "                            const bool isDirectory = entry.is_directory(entryEc) && !entryEc;",
    "                            const uint32_t sizeBytes =",
    "                                isDirectory ? 0u : static_cast<uint32_t>(entry.file_size(entryEc));",
    "                            entryEc.clear();",
    "                            const std::time_t modifiedTime = fileTimeToTimeTMc(entry.last_write_time(entryEc));",
    "                            SceMcTblGetDir tableEntry{};",
    "                            fillMcDirTableEntry(tableEntry,",
    "                                                name,",
    "                                                isDirectory,",
    "                                                sizeBytes,",
    "                                                entryEc ? now : modifiedTime);",
    "                            entries.push_back(tableEntry);",
    "                        }",
    "",
    "                        const size_t entryCount =",
    "                            std::min(entries.size(), maxEntries > 0 ? static_cast<size_t>(maxEntries) : 0u);",
    "                        state.lastGetDirEntries = std::move(entries);",
    "                        state.lastGetDirCursor = entryCount;",
    "                        if (entryCount == 0u || tableAddr == 0u)",
    "                        {",
    "                            result = static_cast<int32_t>(entryCount);",
    "                        }",
    "                        else if (uint8_t *dst = getMemPtr(rdram, tableAddr))",
    "                        {",
    "                            std::memcpy(dst, state.lastGetDirEntries.data(), entryCount * sizeof(SceMcTblGetDir));",
    "                            result = static_cast<int32_t>(entryCount);",
    "                        }",
    "                        else",
    "                        {",
    "                            result = kMcResultDeniedPermit;",
    "                        }",
    "                    }",
    "                }",
    "            }",
    "",
    "            setMcCommandResultLocked(kMcCmdGetDir, result);",
    "        }",
    "        if (::havenNativeMcTraceEnabled()) // haven-local (patch 36)",
    "            RUNTIME_LOG(\"[MC] GetDir port=\" << port << \" mode=\" << mode << \" '\" << rawPath",
    "                                            << \"' maxent=\" << maxEntries << \" -> result=\" << result << std::endl);",
), 1)

a = L(
    "        RUNTIME_LOG(\"[MC] GetInfo port=\" << port << \" type=\" << cardType",
    "                                         << \" free=\" << freeBlocks << \" format=\" << format",
    "                                         << \" result=\" << result);",
)
need(a, "MemoryCard.cpp GetInfo log")
s = s.replace(a, L(
    "        if (::havenNativeMcTraceEnabled()) // haven-local (patch 36)",
    "            RUNTIME_LOG(\"[MC] GetInfo port=\" << port << \" type=\" << cardType",
    "                                             << \" free=\" << freeBlocks << \" format=\" << format",
    "                                             << \" result=\" << result << std::endl);",
), 1)

a = L(
    "            for (McPortState &state : g_mcPorts)",
    "            {",
    "                state.currentDir = \"/\";",
    "                state.formatted = true;",
    "            }",
)
need(a, "MemoryCard.cpp sceMcInit reset")
s = s.replace(a, L(
    "            for (McPortState &state : g_mcPorts)",
    "            {",
    "                state.currentDir = \"/\";",
    "                state.formatted = true;",
    "                state.lastGetDirEntries.clear(); // haven-local (patch 36)",
    "                state.lastGetDirCursor = 0u;",
    "            }",
), 1)

a = L(
    "                        FILE *file = openMcHostFile(hostPath, flags);",
    "                        if (!file)",
    "                        {",
    "                            result = exists ? kMcResultDeniedPermit : kMcResultNoEntry;",
    "                        }",
    "                        else",
    "                        {",
    "                            result = allocateMcFdLocked(file, port, hostPath);",
    "                            if (result < 0)",
    "                            {",
    "                                std::fclose(file);",
    "                            }",
    "                        }",
)
need(a, "MemoryCard.cpp sceMcOpen call")
s = s.replace(a, L(
    "                        std::filesystem::path atomicTempPath;",
    "                        FILE *file = openMcHostFile(hostPath, flags, atomicTempPath); // haven-local (patch 36)",
    "                        if (!file)",
    "                        {",
    "                            result = exists ? kMcResultDeniedPermit : kMcResultNoEntry;",
    "                        }",
    "                        else",
    "                        {",
    "                            result = allocateMcFdLocked(file, port, hostPath, atomicTempPath);",
    "                            if (result < 0)",
    "                            {",
    "                                std::fclose(file);",
    "                                if (!atomicTempPath.empty())",
    "                                {",
    "                                    std::error_code rmEc;",
    "                                    std::filesystem::remove(atomicTempPath, rmEc);",
    "                                }",
    "                            }",
    "                        }",
), 1)

a = '        RUNTIME_LOG("[MC] Sync cmd=" << cmd << " result=" << result);' + nl
need(a, "MemoryCard.cpp Sync log")
s = s.replace(a,
              "        if (::havenNativeMcTraceEnabled()) // haven-local (patch 36)" + nl +
              '            RUNTIME_LOG("[MC] Sync cmd=" << cmd << " result=" << result << std::endl);' + nl, 1)

a = L(
    "                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                    state.currentDir = \"/\";",
    "                    state.formatted = false;",
    "                    result = kMcResultSucceed;",
)
need(a, "MemoryCard.cpp sceMcUnformat reset")
s = s.replace(a, L(
    "                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];",
    "                    state.currentDir = \"/\";",
    "                    state.formatted = false;",
    "                    state.lastGetDirEntries.clear(); // haven-local (patch 36)",
    "                    state.lastGetDirCursor = 0u;",
    "                    result = kMcResultSucceed;",
), 1)
wr(p, s)

# 36b. ps2_runtime.cpp: route default mcRoot to native PC saves directory (<game_root>/saves/mc0 or PS2X_SAVE_DIR).
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = 'extern "C" void havenNativeDiscSetRoot(const char *rootUtf8); // haven-local (patch 35)' + nl
need(a, "ps2_runtime.cpp patch 35 extern")
s = s.replace(a, a +
              'extern "C" bool havenNativeMcEnabled(); // haven-local (patch 36)' + nl +
              'extern "C" void havenNativeMcResolveRootC(const char *elfDirUtf8, char *outBuf, size_t outBufSize); // haven-local (patch 36)' + nl, 1)
a = L(
    "    if (!paths.elfDirectory.empty())",
    "    {",
    "        paths.hostRoot = paths.elfDirectory;",
    "        paths.cdRoot = paths.elfDirectory;",
    "        paths.mcRoot = paths.elfDirectory / \"mc0\";",
    "    }",
)
need(a, "ps2_runtime.cpp configureIoPathsFromElf mcRoot")
s = s.replace(a, L(
    "    if (!paths.elfDirectory.empty())",
    "    {",
    "        paths.hostRoot = paths.elfDirectory;",
    "        paths.cdRoot = paths.elfDirectory;",
    "        paths.mcRoot = paths.elfDirectory / \"mc0\";",
    "    }",
    "    if (::havenNativeMcEnabled()) // haven-local (patch 36: native PC saves/mc0)",
    "    {",
    "        char mcRootBuf[4096]{};",
    "        ::havenNativeMcResolveRootC(paths.elfDirectory.string().c_str(), mcRootBuf, sizeof(mcRootBuf));",
    "        if (mcRootBuf[0] != '\\0')",
    "        {",
    "            paths.mcRoot = normalizeAbsolutePath(std::filesystem::path(mcRootBuf));",
    "        }",
    "    }",
), 1)
wr(p, s)

# 36c. Kernel/Syscalls/RPC.cpp: bypass loading MCMAN.IRX / MCSERV.IRX on the emulated IOP when PS2X_NATIVE_MC != 0.
p = rt / "src/lib/Kernel/Syscalls/RPC.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "namespace ps2_syscalls" + nl
need(a, "RPC.cpp namespace ps2_syscalls")
s = s.replace(a,
              'extern "C" bool havenNativeMcEnabled(); // haven-local (patch 36)' + nl +
              'extern "C" bool havenNativeMcIsMcIrx(const char *modulePath); // haven-local (patch 36)' + nl + a, 1)
a = L(
    "        if (!runtime)",
    "        {",
    "            setReturnS32(ctx, -1);",
    "            return;",
    "        }",
    "",
    "        const auto loaded = runtime->loadIopModule(modulePath, arguments.empty() ? nullptr : arguments.data(), static_cast<uint32_t>(arguments.size()));",
)
need(a, "RPC.cpp SifLoadModule loadIopModule")
s = s.replace(a, L(
    "        if (::havenNativeMcEnabled() && ::havenNativeMcIsMcIrx(modulePath.c_str())) // haven-local (patch 36)",
    "        {",
    "            int32_t syntheticId = 0x1F01;",
    "            {",
    "                std::lock_guard<std::mutex> lock(g_rpc_mutex);",
    "                static int32_t s_nextNativeMcModId = 0x1F01;",
    "                syntheticId = s_nextNativeMcModId++;",
    "            }",
    "            trackSifModuleLoadExternal(modulePath, syntheticId);",
    "            logSifModuleAction(\"native-pc-mc-skip\", syntheticId, modulePath, 1u);",
    "            setReturnS32(ctx, syntheticId);",
    "            return;",
    "        }",
    "",
    "        if (!runtime)",
    "        {",
    "            setReturnS32(ctx, -1);",
    "            return;",
    "        }",
    "",
    "        const auto loaded = runtime->loadIopModule(modulePath, arguments.empty() ? nullptr : arguments.data(), static_cast<uint32_t>(arguments.size()));",
), 1)
wr(p, s)

# 36d. ps2xIOP/src/emulator/iop_emulator.cpp: skip attaching raw 8 MB mc0.ps2 virtual card image when PS2X_NATIVE_MC != 0.
p = rt.parent / "ps2xIOP/src/emulator/iop_emulator.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "        void attachMemoryCard()",
    "        {",
    "            // Slot 1 is a raw card image next to the folder the HLE memory card services use.",
    "            const std::string root = host.hostPath(HostPathKind::MemoryCardRoot);",
)
need(a, "iop_emulator.cpp attachMemoryCard")
s = s.replace(a, L(
    "        void attachMemoryCard()",
    "        {",
    "            if (const char *nativeMc = std::getenv(\"PS2X_NATIVE_MC\");",
    "                !nativeMc || !*nativeMc ||",
    "                (std::string(nativeMc) != \"0\" && std::string(nativeMc) != \"false\" &&",
    "                 std::string(nativeMc) != \"off\" && std::string(nativeMc) != \"no\")) // haven-local (patch 36)",
    "            {",
    "                return;",
    "            }",
    "            // Slot 1 is a raw card image next to the folder the HLE memory card services use.",
    "            const std::string root = host.hostPath(HostPathKind::MemoryCardRoot);",
), 1)
wr(p, s)
changed.append("Native PC memory cards (#11: PC saves/mc0 + SCE_CREAT/GetDir fixes + atomic writes + MCMAN/MCSERV bypass)")

# 37. PC Graphics & Display Settings Menu (#17): MSAA, Anisotropic Filtering, Fullscreen/Borderless,
#     Aspect Ratio, Scaling Filter, FPS Counter, and Debug Overlay hidden by default (F2 menu, F1 debugger,
#     Alt+Enter / F11 fullscreen, saved to haven_settings.ini).
for dst_rel in ("include/haven_gfx_settings.h", "src/lib/gs/haven_gfx_settings.h"):
    put(rt / dst_rel, (tools / "haven_gfx_settings.h").read_bytes())
put(rt / "src/lib/haven_graphics_menu.inl", (tools / "haven_graphics_menu.inl").read_bytes())

# 37a. Hide Runtime Debugger overlay by default (F1 toggles).
p = rt / "include/ps2_debug_panel.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "    bool m_visible = true;" + nl
need(a, "ps2_debug_panel.h m_visible")
s = s.replace(a, "    bool m_visible = false; // haven-local (patch 37): hidden by default, F1 toggles" + nl, 1)
wr(p, s)

# 37b. Hook Haven Graphics & Display Settings menu (F2 / Alt+Enter / F11 / startup toast / FPS) into PS2DebugPanel::draw.
p = rt / "src/lib/ps2_debug_panel.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "#include \"raylib.h\"" + nl + "#endif" + nl
need(a, "ps2_debug_panel.cpp raylib include")
s = s.replace(a, "#include \"raylib.h\"" + nl + "#include \"haven_graphics_menu.inl\" // haven-local (patch 37)" + nl + "#endif" + nl, 1)

a = L(
    "    if (IsKeyPressed(KEY_F1))",
    "    {",
    "        toggleVisible();",
    "    }",
    "",
    "    if (!m_visible)",
    "    {",
    "        return;",
    "    }",
    "",
    "    rlImGuiBegin();",
    "",
    "    ImGui::SetNextWindowSize(ImVec2(780.0f, 620.0f), ImGuiCond_FirstUseEver);",
    "    if (ImGui::Begin(\"Runtime Debugger\", &m_visible, ImGuiWindowFlags_MenuBar))",
)
need(a, "ps2_debug_panel.cpp draw entry")
s = s.replace(a, L(
    "    static bool s_havenMenuVisible = false; // haven-local (patch 37)",
    "    bool showToast = false, showFps = false;",
    "    float toastAlpha = 0.0f;",
    "    if (!havenBeginOverlays(m_visible, s_havenMenuVisible, showToast, toastAlpha, showFps))",
    "    {",
    "        return;",
    "    }",
    "",
    "    rlImGuiBegin();",
    "    havenDrawGraphicsOverlays(m_visible, s_havenMenuVisible, showToast, toastAlpha, showFps);",
    "",
    "    if (m_visible) {",
    "    ImGui::SetNextWindowSize(ImVec2(780.0f, 620.0f), ImGuiCond_FirstUseEver);",
    "    if (ImGui::Begin(\"Runtime Debugger\", &m_visible, ImGuiWindowFlags_MenuBar))",
), 1)

a_end = L(
    "    ImGui::End();",
    "",
    "    rlImGuiEnd();",
)
need(a_end, "ps2_debug_panel.cpp draw end")
s = s.replace(a_end, L(
    "    ImGui::End();",
    "    } // end if (m_visible)",
    "",
    "    rlImGuiEnd();",
), 1)
wr(p, s)

# 37c. Hook live presentation filter & aspect ratio into ps2_runtime.cpp.
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a_inc = "#include \"ps2_runtime.h\"" + nl
need(a_inc, "ps2_runtime.cpp include")
s = s.replace(a_inc, a_inc + "#include \"haven_gfx_settings.h\" // haven-local (patch 37)" + nl, 1)

a_draw = L(
    "        const float scale = std::min(screenWidth / srcWidth, screenHeight / srcHeight);",
    "        const float dstWidth = srcWidth * scale;",
    "        const float dstHeight = srcHeight * scale;",
    "        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};",
    "        const Rectangle dstRect{",
    "            (screenWidth - dstWidth) * 0.5f,",
    "            (screenHeight - dstHeight) * 0.5f,",
    "            dstWidth,",
    "            dstHeight};",
    "        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);",
)
need(a_draw, "ps2_runtime.cpp DrawTexturePro")
s = s.replace(a_draw, L(
    "        const int aspectMode = havenGfxSettings().aspectMode.load(std::memory_order_relaxed); // haven-local (patch 37 / Item #15)",
    "        havenGfxSettings().windowAspect.store(screenWidth / std::max(1.0f, screenHeight), std::memory_order_relaxed);",
    "        float dstWidth = screenWidth, dstHeight = screenHeight;",
    "        if (aspectMode != 6) // 6 = stretch the 4:3 picture to the window",
    "        {",
    "            const float targetAspect = havenPresentAspect(); // 4:3 * widescreen factor (true Hor+ widescreen)",
    "            if (screenWidth / std::max(1.0f, screenHeight) > targetAspect)",
    "            {",
    "                dstHeight = screenHeight;",
    "                dstWidth = dstHeight * targetAspect;",
    "            }",
    "            else",
    "            {",
    "                dstWidth = screenWidth;",
    "                dstHeight = dstWidth / targetAspect;",
    "            }",
    "        }",
    "        const int wantFilter = havenGfxSettings().presentFilter.load(std::memory_order_relaxed);",
    "        SetTextureFilter(frameTex, wantFilter ? TEXTURE_FILTER_BILINEAR : TEXTURE_FILTER_POINT);",
    "        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};",
    "        const Rectangle dstRect{",
    "            (screenWidth - dstWidth) * 0.5f,",
    "            (screenHeight - dstHeight) * 0.5f,",
    "            dstWidth,",
    "            dstHeight};",
    "        DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);",
), 1)
wr(p, s)

# 37d. Suppress guest pad input in scePadRead while the PC Graphics & Display Options menu is open
#      (and briefly after closing so the closing O/Esc press doesn't back out of Haven's Game Options menu).
p = rt / "src/lib/Kernel/Stubs/Pad.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a_pad_inc = "#include \"Pad.h\"" + nl
need(a_pad_inc, "Stubs/Pad.cpp include")
s = s.replace(a_pad_inc, a_pad_inc + "#include \"haven_gfx_settings.h\" // haven-local (patch 37)" + nl, 1)

a_pad_rd = L(
    "        if (!readPadPortData(port, slot, runtime, data, dataAddr))",
    "        {",
    "            setReturnS32(ctx, 0);",
    "            return;",
    "        }",
)
need(a_pad_rd, "Stubs/Pad.cpp scePadRead")
s = s.replace(a_pad_rd, a_pad_rd + L(
    "        if (havenGfxSettings().menuOpen.load(std::memory_order_relaxed) != 0 ||",
    "            havenGfxSettings().padSuppressFrames.load(std::memory_order_relaxed) > 0) // haven-local (patch 37)",
    "        {",
    "            data[2] = 0xFFu; data[3] = 0xFFu;",
    "            data[4] = 0x80u; data[5] = 0x80u; data[6] = 0x80u; data[7] = 0x80u;",
    "        }",
), 1)
wr(p, s)
changed.append("PC Graphics & Display Settings menu (#17: F2 menu, MSAA, Anisotropic Filtering, Fullscreen/Borderless, debug overlay hidden by default)")

# ---------------------------------------------------------------------------
# 38. Native PC Controllers (#12, tools/haven_native_pad.inl):
#     - Bypass IOP SIO2MAN.IRX / PADMAN.IRX in SifLoadModule (PS2X_NATIVE_PAD=0 reverts).
#     - Rebindable keyboard + mouse buttons, mouse look -> right stick, per-port gamepad
#       with radial deadzone & analog triggers, native Windows XInput rumble in scePadSetActDirect,
#       auto-detected PlayStation / Xbox / Keyboard prompt style, and quiet pad tracing (PS2X_PAD_TRACE=1).
# ---------------------------------------------------------------------------
put(rt / "include/haven_native_pad.inl", (tools / "haven_native_pad.inl").read_bytes())

# 38a. RPC.cpp: bypass SIO2MAN.IRX / PADMAN.IRX when PS2X_NATIVE_PAD != 0
p = rt / "src/lib/Kernel/Syscalls/RPC.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a_rpc_ns = 'extern "C" bool havenNativeMcEnabled(); // haven-local (patch 36)' + nl
need(a_rpc_ns, "RPC.cpp patch 36 anchor")
s = s.replace(a_rpc_ns,
              '#include "haven_native_pad.inl" // haven-local (patch 38)' + nl + a_rpc_ns, 1)
a_rpc_mc = '        if (::havenNativeMcEnabled() && ::havenNativeMcIsMcIrx(modulePath.c_str())) // haven-local (patch 36)'
need(a_rpc_mc, "RPC.cpp SifLoadModule patch 36 anchor")
s = s.replace(a_rpc_mc, L(
    "        if (haven_pad::enabled() && haven_pad::isPadIrxModule(modulePath.c_str())) // haven-local (patch 38)",
    "        {",
    "            int32_t syntheticId = 0x1F20;",
    "            {",
    "                std::lock_guard<std::mutex> lock(g_rpc_mutex);",
    "                static int32_t s_nextNativePadModId = 0x1F20;",
    "                syntheticId = s_nextNativePadModId++;",
    "            }",
    "            trackSifModuleLoadExternal(modulePath, syntheticId);",
    "            logSifModuleAction(\"native-pc-pad-skip\", syntheticId, modulePath, 1u);",
    "            setReturnS32(ctx, syntheticId);",
    "            return;",
    "        }",
    "",
) + a_rpc_mc, 1)
wr(p, s)

# 38b. Pad.cpp: full native PC input (rebindable keys/mouse, mouse look, deadzone, rumble, quiet logs)
p = rt / "src/lib/Kernel/Stubs/Pad.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a_pad_h = '#include "haven_gfx_settings.h" // haven-local (patch 37)' + nl
need(a_pad_h, "Pad.cpp patch 37 include anchor")
s = s.replace(a_pad_h,
              a_pad_h +
              '#define HAVEN_NATIVE_PAD_WITH_RAYLIB // haven-local (patch 38)' + nl +
              '#define HAVEN_NATIVE_PAD_DEFINE_RUMBLE_IMPL // haven-local (patch 38)' + nl +
              '#include "haven_native_pad.inl" // haven-local (patch 38)' + nl, 1)

# Replace applyGamepadState + applyKeyboardState with native PC input implementation
a_gp_start = "        void applyGamepadState(PadInputState &state)" + nl
a_kb_end = L(
    "            if (ax != 0.0f || ay != 0.0f)",
    "            {",
    "                state.lx = axisToByte(ax);",
    "                state.ly = axisToByte(ay);",
    "            }",
    "        }",
)
i_gp = s.find(a_gp_start)
i_kb = s.find(a_kb_end, i_gp if i_gp >= 0 else 0)
if i_gp < 0 or i_kb < 0:
    sys.exit("apply_runtime_patches: Pad.cpp applyGamepadState/applyKeyboardState not found")
native_pad_impl = L(
    "        int findGamepadForPort(int port)",
    "        {",
    "            int found = 0;",
    "            for (int i = 0; i < 4; ++i)",
    "            {",
    "                if (IsGamepadAvailable(i))",
    "                {",
    "                    if (found == port) return i;",
    "                    ++found;",
    "                }",
    "            }",
    "            return -1;",
    "        }",
    "",
    "        void applyGamepadState(PadInputState &state, int port)",
    "        {",
    "            if (!IsWindowReady()) return;",
    "            const int gamepad = findGamepadForPort(port);",
    "            if (gamepad < 0) return;",
    "",
    "            auto &cfg = havenGfxSettings();",
    "            const float dz = static_cast<float>(std::clamp(cfg.stickDeadzonePct.load(std::memory_order_relaxed), 5, 35)) / 100.0f;",
    "",
    "            float lx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X);",
    "            float ly = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y);",
    "            float rx = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X);",
    "            float ry = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y);",
    "            haven_pad::applyRadialDeadzone(lx, ly, dz);",
    "            haven_pad::applyRadialDeadzone(rx, ry, dz);",
    "            state.lx = axisToByte(lx);",
    "            state.ly = axisToByte(ly);",
    "            state.rx = axisToByte(rx);",
    "            state.ry = axisToByte(ry);",
    "",
    "            const uint16_t prevBtns = state.buttons;",
    "            setButton(state, kPadBtnUp, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_UP));",
    "            setButton(state, kPadBtnDown, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN));",
    "            setButton(state, kPadBtnLeft, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT));",
    "            setButton(state, kPadBtnRight, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT));",
    "",
    "            setButton(state, kPadBtnCross, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN));",
    "            setButton(state, kPadBtnCircle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT));",
    "            setButton(state, kPadBtnSquare, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT));",
    "            setButton(state, kPadBtnTriangle, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP));",
    "",
    "            setButton(state, kPadBtnL1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1));",
    "            setButton(state, kPadBtnR1, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1));",
    "            const bool l2Axis = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_TRIGGER) > -0.5f;",
    "            const bool r2Axis = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_TRIGGER) > -0.5f;",
    "            setButton(state, kPadBtnL2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2) || l2Axis);",
    "            setButton(state, kPadBtnR2, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2) || r2Axis);",
    "",
    "            setButton(state, kPadBtnL3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_LEFT_THUMB));",
    "            setButton(state, kPadBtnR3, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_RIGHT_THUMB));",
    "",
    "            setButton(state, kPadBtnSelect, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_LEFT));",
    "            setButton(state, kPadBtnStart, IsGamepadButtonDown(gamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT));",
    "",
    "            if (port == 0 && (state.buttons != prevBtns || lx != 0.0f || ly != 0.0f || rx != 0.0f || ry != 0.0f))",
    "            {",
    "                cfg.lastInputDevice.store(1, std::memory_order_relaxed);",
    "                cfg.lastGamepadStyle.store(haven_pad::detectGamepadStyle(gamepad), std::memory_order_relaxed);",
    "            }",
    "        }",
    "",
    "        void applyKeyboardState(PadInputState &state, bool allowAnalog, int port)",
    "        {",
    "            if (!IsWindowReady() || port != 0) return;",
    "            auto &cfg = havenGfxSettings();",
    "            auto bindDown = [&](int act) -> bool {",
    "                return haven_pad::isBindDown(cfg.keyBinds[act].load(std::memory_order_relaxed));",
    "            };",
    "            auto isKeyBoundAnywhere = [&](int keyCode) -> bool {",
    "                for (int i = 0; i < HavenGfxSettings::kNumKeyBinds; ++i)",
    "                    if (cfg.keyBinds[i].load(std::memory_order_relaxed) == keyCode) return true;",
    "                return false;",
    "            };",
    "",
    "            const uint16_t prevBtns = state.buttons;",
    "            const bool spaceAlias = !isKeyBoundAnywhere(KEY_SPACE) && IsKeyDown(KEY_SPACE);",
    "            const bool escAlias   = !isKeyBoundAnywhere(KEY_ESCAPE) && IsKeyDown(KEY_ESCAPE);",
    "",
    "            setButton(state, kPadBtnUp,       bindDown(HAVEN_ACT_DPAD_UP));",
    "            setButton(state, kPadBtnDown,     bindDown(HAVEN_ACT_DPAD_DOWN));",
    "            setButton(state, kPadBtnLeft,     bindDown(HAVEN_ACT_DPAD_LEFT));",
    "            setButton(state, kPadBtnRight,    bindDown(HAVEN_ACT_DPAD_RIGHT));",
    "",
    "            setButton(state, kPadBtnCross,    bindDown(HAVEN_ACT_CROSS) || spaceAlias);",
    "            setButton(state, kPadBtnCircle,   bindDown(HAVEN_ACT_CIRCLE) || escAlias);",
    "            setButton(state, kPadBtnSquare,   bindDown(HAVEN_ACT_SQUARE));",
    "            setButton(state, kPadBtnTriangle, bindDown(HAVEN_ACT_TRIANGLE));",
    "",
    "            setButton(state, kPadBtnL1,       bindDown(HAVEN_ACT_L1));",
    "            setButton(state, kPadBtnR1,       bindDown(HAVEN_ACT_R1));",
    "            setButton(state, kPadBtnL2,       bindDown(HAVEN_ACT_L2));",
    "            setButton(state, kPadBtnR2,       bindDown(HAVEN_ACT_R2));",
    "",
    "            setButton(state, kPadBtnL3,       bindDown(HAVEN_ACT_L3));",
    "            setButton(state, kPadBtnR3,       bindDown(HAVEN_ACT_R3));",
    "            setButton(state, kPadBtnStart,    bindDown(HAVEN_ACT_START));",
    "            setButton(state, kPadBtnSelect,   bindDown(HAVEN_ACT_SELECT));",
    "",
    "            bool kbActive = (state.buttons != prevBtns);",
    "            if (!allowAnalog)",
    "            {",
    "                if (kbActive) cfg.lastInputDevice.store(0, std::memory_order_relaxed);",
    "                return;",
    "            }",
    "",
    "            float ax = 0.0f, ay = 0.0f;",
    "            if (bindDown(HAVEN_ACT_MOVE_RIGHT)) ax += 1.0f;",
    "            if (bindDown(HAVEN_ACT_MOVE_LEFT))  ax -= 1.0f;",
    "            if (bindDown(HAVEN_ACT_MOVE_DOWN))  ay += 1.0f;",
    "            if (bindDown(HAVEN_ACT_MOVE_UP))    ay -= 1.0f;",
    "            if (ax != 0.0f || ay != 0.0f)",
    "            {",
    "                state.lx = axisToByte(ax);",
    "                state.ly = axisToByte(ay);",
    "                kbActive = true;",
    "            }",
    "",
    "            // Mouse look -> right analog stick (rx, ry)",
    "            auto &mb = haven_pad::mouseBridge();",
    "            const int dx100 = mb.deltaX100.exchange(0, std::memory_order_relaxed);",
    "            const int dy100 = mb.deltaY100.exchange(0, std::memory_order_relaxed);",
    "            if (mb.mouseLookActive.load(std::memory_order_relaxed) != 0 && (dx100 != 0 || dy100 != 0))",
    "            {",
    "                const float sens = std::clamp(cfg.mouseSensitivity.load(std::memory_order_relaxed), 0.25f, 4.0f);",
    "                const float invY = cfg.invertMouseY.load(std::memory_order_relaxed) ? -1.0f : 1.0f;",
    "                const float rx = std::clamp((static_cast<float>(dx100) / 100.0f) * 0.085f * sens, -1.0f, 1.0f);",
    "                const float ry = std::clamp((static_cast<float>(dy100) / 100.0f) * 0.085f * sens * invY, -1.0f, 1.0f);",
    "                state.rx = axisToByte(rx);",
    "                state.ry = axisToByte(ry);",
    "                kbActive = true;",
    "            }",
    "            if (kbActive) cfg.lastInputDevice.store(0, std::memory_order_relaxed);",
    "        }",
)
s = s[:i_gp] + native_pad_impl + s[i_kb + len(a_kb_end):]

# Pass port to applyGamepadState / applyKeyboardState
a_call = L(
    "                    applyGamepadState(state);",
    "                    applyKeyboardState(state, portState.analogMode);",
)
need(a_call, "Pad.cpp applyGamepadState/applyKeyboardState call")
s = s.replace(a_call, L(
    "                    applyGamepadState(state, port);",
    "                    applyKeyboardState(state, portState.analogMode, port);",
), 1)

# Suppress guest pad during interactive rebind capture as well, and apply per-camera-mode inversion during gameplay
a_sup = (
    "            havenGfxSettings().padSuppressFrames.load(std::memory_order_relaxed) > 0) // haven-local (patch 37)" + nl +
    "        {" + nl +
    "            data[2] = 0xFFu; data[3] = 0xFFu;" + nl +
    "            data[4] = 0x80u; data[5] = 0x80u; data[6] = 0x80u; data[7] = 0x80u;" + nl +
    "        }" + nl
)
need(a_sup, "Pad.cpp padSuppressFrames anchor")
s = s.replace(a_sup,
              "            havenGfxSettings().padSuppressFrames.load(std::memory_order_relaxed) > 0 ||" + nl +
              "            havenGfxSettings().rebindAction.load(std::memory_order_relaxed) >= 0) // haven-local (patch 37+38)" + nl +
              "        {" + nl +
              "            data[2] = 0xFFu; data[3] = 0xFFu;" + nl +
              "            data[4] = 0x80u; data[5] = 0x80u; data[6] = 0x80u; data[7] = 0x80u;" + nl +
              "        }" + nl +
              "        else" + nl +
              "        {" + nl +
              "            haven_pad::applyCameraInvert(rdram, port, data); // haven-local: per-camera-mode invert" + nl +
              "        }" + nl, 1)

# Wire scePadSetActDirect to native Windows XInput rumble
a_act = L(
    "    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)",
    "    {",
    "        (void)rdram;",
    "        (void)runtime;",
    "        setReturnS32(ctx, 1);",
    "    }",
)
need(a_act, "Pad.cpp scePadSetActDirect")
s = s.replace(a_act, L(
    "    void scePadSetActDirect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)",
    "    {",
    "        (void)runtime;",
    "        const int port = static_cast<int>(getRegU32(ctx, 4));",
    "        const uint32_t dataAddr = getRegU32(ctx, 6);",
    "        const uint8_t *act = getConstMemPtr(rdram, dataAddr);",
    "        if (act)",
    "            haven_pad::setRumble(port, act[0], act[1]);",
    "        setReturnS32(ctx, 1);",
    "    }",
), 1)

# Gate noisy [haven-pad] trace behind PS2X_PAD_TRACE=1
a_tr1 = "            if (count <= 20u || (count % 600u) == 0u)"
if a_tr1 in s:
    s = s.replace(a_tr1, "            if (haven_pad::traceEnabled() && (count <= 20u || (count % 600u) == 0u))", 1)
a_tr2 = "            if ((data[2] != 0xFFu || data[3] != 0xFFu) && ++s_havenBtnLogs <= 200u)"
if a_tr2 in s:
    s = s.replace(a_tr2, "            if (haven_pad::traceEnabled() && (data[2] != 0xFFu || data[3] != 0xFFu) && ++s_havenBtnLogs <= 200u)", 1)

wr(p, s)
changed.append("Native PC Controllers (#12: SIO2MAN/PADMAN IOP bypass, rebindable keys/mouse, mouse look, radial deadzone, XInput rumble)")


# 39. Native PC sound (#9, tools/haven_native_sound.inl): the game's sound driver NUSOUND2.IRX (SCEE MultiStream V5)
#     statically recompiled to C++ (tools/irx_recomp.py -> tools/haven_nusound2_rec.inl) and run on host threads with
#     small native IOP services (threads, semaphores, 60 Hz timer, sysmem, SIF DMA, cdvdman/ioman on the native disc
#     store); LIBSD + SPU2 replaced by a native SPU2 voice engine (tools/haven_native_spu.inl) rendered straight in the
#     PC audio callback. NUSOUND2/LIBSD/SDRDRV are no longer loaded on the emulated IOP. PS2X_NATIVE_SOUND=0 = old path.
# ---------------------------------------------------------------------------
for name in ("haven_native_sound.inl", "haven_native_spu.inl", "haven_nusound2_rec.inl"):
    put(rt / "src/lib" / name, (tools / name).read_bytes())

# 39a. ps2_audio_stream.cpp: the native driver lives in this file; its SPU output is mixed in the host audio callback.
p = rt / "src/lib/ps2_audio_stream.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '    extern "C" void havenFmvAudioMixInto(int16_t *out, size_t frames); // haven-local (patch 34)' + nl
need(a, "ps2_audio_stream.cpp patch 34 declaration")
s = s.replace(a, a + '    extern "C" void havenNativeSoundMixInto(int16_t *out, size_t frames); // haven-local (patch 39)' + nl, 1)
a = '        havenFmvAudioMixInto(static_cast<int16_t *>(buffer), frames); // haven-local (patch 34)' + nl
need(a, "ps2_audio_stream.cpp patch 34 mix call")
s = s.replace(a, a + '        havenNativeSoundMixInto(static_cast<int16_t *>(buffer), frames); // haven-local (patch 39)' + nl, 1)
if not s.endswith(nl):
    s += nl
s += nl + '#include "haven_native_sound.inl" // haven-local (patch 39): native NUSOUND2 driver + native SPU2' + nl
wr(p, s)

# 39b. ps2_runtime.cpp: SID 0x12345 (the driver's RPC server) is answered by the native driver.
p = rt / "src/lib/ps2_runtime.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept",
    "{",
    "    return m_iopSubsystem->canBindRpc(sid);",
    "}",
)
need(a, "ps2_runtime.cpp canBindIopRpc")
s = s.replace(a, L(
    'extern "C" bool havenNativeSoundOwnsSid(uint32_t sid); // haven-local (patch 39)',
    'extern "C" bool havenNativeSoundRpc(uint8_t *rdram, uint32_t sid, uint32_t fno, uint32_t sendAddr, uint32_t sendSize,',
    '                                    uint32_t recvAddr, uint32_t recvSize); // haven-local (patch 39)',
    "",
    "bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept",
    "{",
    "    if (::havenNativeSoundOwnsSid(sid)) // haven-local (patch 39)",
    "        return true;",
    "    return m_iopSubsystem->canBindRpc(sid);",
    "}",
), 1)
a = L(
    "ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)",
    "{",
    "    ps2x::iop::RpcResult result{};",
)
need(a, "ps2_runtime.cpp handleIopRpc")
s = s.replace(a, a + L(
    "    if (::havenNativeSoundOwnsSid(request.sid) && // haven-local (patch 39): native sound driver",
    "        ::havenNativeSoundRpc(rdram, request.sid, request.function, request.send.address, request.send.size,",
    "                              request.receive.address, request.receive.size))",
    "    {",
    "        result.handled = true;",
    "        result.resultAddress = request.receive.address; // the reply is already in the receive buffer",
    "        return result;",
    "    }",
), 1)
a = "static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)" + nl
need(a, "ps2_runtime.cpp UploadFrame")
s = s.replace(a, 'extern "C" void havenNativeSoundNoteVsync(uint64_t tick); // haven-local (patch 39)' + nl + a, 1)
a = "    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();" + nl
need(a, "ps2_runtime.cpp UploadFrame currentTick")
s = s.replace(a, a + "    ::havenNativeSoundNoteVsync(currentTick); // haven-local (patch 39): sound follows the game clock in slow scenes" + nl, 1)
wr(p, s)

# 39c. RPC.cpp SifLoadModule: NUSOUND2.IRX starts the native driver; LIBSD.IRX / SDRDRV.IRX are not needed
#      (the native driver has its own SPU2 and movie sound is native since patch 34).
p = rt / "src/lib/Kernel/Syscalls/RPC.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = '#include "haven_native_pad.inl" // haven-local (patch 38)' + nl
need(a, "RPC.cpp patch 38 include")
s = s.replace(a, a + L(
    'extern "C" bool havenNativeSoundIsDriverIrx(const char *path); // haven-local (patch 39)',
    'extern "C" bool havenNativeSoundIsSpuIrx(const char *path);    // haven-local (patch 39)',
    'extern "C" bool havenNativeSoundLoadDriver(const char *path);  // haven-local (patch 39)',
    'extern "C" bool havenFmvAudioEnabled();                         // haven-local (patch 34)',
) + nl, 1)
a = '        if (haven_pad::enabled() && haven_pad::isPadIrxModule(modulePath.c_str())) // haven-local (patch 38)'
need(a, "RPC.cpp SifLoadModule patch 38 anchor")
s = s.replace(a, L(
    "        if ((::havenNativeSoundIsDriverIrx(modulePath.c_str()) && ::havenNativeSoundLoadDriver(modulePath.c_str())) ||",
    "            (::havenNativeSoundIsSpuIrx(modulePath.c_str()) && ::havenFmvAudioEnabled())) // haven-local (patch 39)",
    "        {",
    "            int32_t syntheticId = 0x1F40;",
    "            {",
    "                std::lock_guard<std::mutex> lock(g_rpc_mutex);",
    "                static int32_t s_nextNativeSoundModId = 0x1F40;",
    "                syntheticId = s_nextNativeSoundModId++;",
    "            }",
    "            trackSifModuleLoadExternal(modulePath, syntheticId);",
    "            logSifModuleAction(\"native-pc-sound\", syntheticId, modulePath, 1u);",
    "            setReturnS32(ctx, syntheticId);",
    "            return;",
    "        }",
    "",
) + a, 1)
wr(p, s)
changed.append("Native PC sound (#9: NUSOUND2 recompiled to C++, native IOP services, native SPU2 in the audio callback)")

# 40. PS2 EE FPU CVT.W.S rounds toward zero (truncation), NOT round-to-nearest!
#     The R5900 COP1 only implements RZ rounding and GCC emits cvt.w.s for every (int)float cast.
#     Using nearbyintf() broke NuFmod (returning negative values when frac >= 0.5) and
#     NuAnimDataCalcTime (jumping to the next 32-frame chunk 0.5 frames early -> local_time < 1.0,
#     frame = -1, causing moving platforms to vanish for 2-4 frames and drop Haven through them).
p = rt / "include/ps2_runtime_macros.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "#define FPU_CVT_W_S(a) ((int32_t)nearbyintf((float)(a)))"
need(a, "ps2_runtime_macros.h FPU_CVT_W_S")
s = s.replace(a, L(
    "// haven-local (patch 40): PS2 R5900 EE CVT.W.S always truncates toward zero (RZ) with saturation.",
    "inline int32_t ps2_cvt_w_s(float a)",
    "{",
    "    uint32_t bits;",
    "    std::memcpy(&bits, &a, sizeof(bits));",
    "    if ((bits & 0x7F800000u) == 0u)",
    "        return 0;",
    "    if (a >= 2147483648.0f)",
    "        return 0x7FFFFFFF;",
    "    if (a <= -2147483648.0f)",
    "        return static_cast<int32_t>(0x80000000u);",
    "    if (std::isnan(a))",
    "        return (bits & 0x80000000u) ? static_cast<int32_t>(0x80000000u) : 0x7FFFFFFF;",
    "    return static_cast<int32_t>(a);",
    "}",
    "#define FPU_CVT_W_S(a) ps2_cvt_w_s((float)(a))",
).rstrip(nl), 1)
wr(p, s)
changed.append("EE FPU CVT.W.S truncate toward zero (fixes moving platform flicker / fall-through)")

# 41. PS2 GS sprite rasterization uses ceiling on 12.4 fixed-point (X0 <= x < X1), not truncation.
#     Truncating v.x - (ofx >> 4) shifted fractional-coordinate sprites like levstation's
#     Z16->CT16 depth-to-T8H haze copy (d=(7.75,-0.25)-(15.75,447.25)) 1 pixel left (7..14
#     instead of 8..15), leaving every 8th pixel's T8H byte unwritten (vertical dark dashed lines).
p = rt / "src/lib/gs/gs_cpu_backend.cpp"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = L(
    "    int ofx = ctx.xyoffset.ofx >> 4;",
    "    int ofy = ctx.xyoffset.ofy >> 4;",
    "",
    "    int x0 = static_cast<int>(v0.x) - ofx;",
    "    int y0 = static_cast<int>(v0.y) - ofy;",
    "    int x1 = static_cast<int>(v1.x) - ofx;",
    "    int y1 = static_cast<int>(v1.y) - ofy;",
    "    u32 z1 = static_cast<u32>(v1.z);",
)
need(a, "GSCpuBackend::DrawSprite bounds")
s = s.replace(a, L(
    "    // haven-local (patch 41): PS2 GS sprites cover integer pixels with X0 <= x < X1 (ceil).",
    "    const float ofxF = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;",
    "    const float ofyF = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;",
    "",
    "    int x0 = static_cast<int>(std::ceil(v0.x - ofxF));",
    "    int y0 = static_cast<int>(std::ceil(v0.y - ofyF));",
    "    int x1 = static_cast<int>(std::ceil(v1.x - ofxF));",
    "    int y1 = static_cast<int>(std::ceil(v1.y - ofyF));",
    "    u32 z1 = static_cast<u32>(v1.z);",
), 1)
wr(p, s)
changed.append("GS DrawSprite ceil rounding on 12.4 coords (fixes vertical dashed lines in levstation haze)")


# 42. EE FPU compares as the R5900 does them (ps2_runtime_macros.h). The EE FPU has no Inf / NaN: exponent 255
#     is an ordinary huge number (x / 0 gives +-0x7FFFFFFF, which the host sees as NaN) and denormals are zero.
#     Host compares said "unordered" (false for C.LT / C.LE / C.EQ) for those values - e.g. a distance or
#     slab test after a division by zero. With a special operand the compare now goes through the same
#     PS2 -> double conversion as the slow arithmetic paths; "unordered" is never true. Normal numbers keep the
#     plain host compare (same speed).
p = rt / "include/ps2_runtime_macros.h"
s = rd(p)
nl = "\r\n" if "\r\n" in s else "\n"
a = "// True when a, b and the host result r are all normal numbers, so r is also the PS2 result." + nl
need(a, "ps2_runtime_macros.h ps2_fall_normal anchor")
s = s.replace(a, L(
    "// haven-local (patch 42): EE FPU compares - no Inf / NaN (exponent 255 is a number), denormals are zero.",
    "inline bool ps2_fclt(float a, float b) { return (ps2_fspecial(a) | ps2_fspecial(b)) ? (ps2_to_double(a) < ps2_to_double(b)) : (a < b); }",
    "inline bool ps2_fcle(float a, float b) { return (ps2_fspecial(a) | ps2_fspecial(b)) ? (ps2_to_double(a) <= ps2_to_double(b)) : (a <= b); }",
    "inline bool ps2_fceq(float a, float b) { return (ps2_fspecial(a) | ps2_fspecial(b)) ? (ps2_to_double(a) == ps2_to_double(b)) : (a == b); }",
    "",
) + a, 1)
reps = [
    ("#define FPU_C_UN_S(a, b) (isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_UN_S(a, b) (0) // haven-local (patch 42): never unordered"),
    ("#define FPU_C_EQ_S(a, b) ((float)(a) == (float)(b))", "#define FPU_C_EQ_S(a, b) ps2_fceq((float)(a), (float)(b))"),
    ("#define FPU_C_UEQ_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_UEQ_S(a, b) ps2_fceq((float)(a), (float)(b))"),
    ("#define FPU_C_OLT_S(a, b) ((float)(a) < (float)(b))", "#define FPU_C_OLT_S(a, b) ps2_fclt((float)(a), (float)(b))"),
    ("#define FPU_C_ULT_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_ULT_S(a, b) ps2_fclt((float)(a), (float)(b))"),
    ("#define FPU_C_OLE_S(a, b) ((float)(a) <= (float)(b))", "#define FPU_C_OLE_S(a, b) ps2_fcle((float)(a), (float)(b))"),
    ("#define FPU_C_ULE_S(a, b) ((float)(a) <= (float)(b) || isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_ULE_S(a, b) ps2_fcle((float)(a), (float)(b))"),
    ("#define FPU_C_NGLE_S(a, b) (isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_NGLE_S(a, b) (0)"),
    ("#define FPU_C_SEQ_S(a, b) ((float)(a) == (float)(b))", "#define FPU_C_SEQ_S(a, b) ps2_fceq((float)(a), (float)(b))"),
    ("#define FPU_C_NGL_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_NGL_S(a, b) ps2_fceq((float)(a), (float)(b))"),
    ("#define FPU_C_LT_S(a, b) ((float)(a) < (float)(b))", "#define FPU_C_LT_S(a, b) ps2_fclt((float)(a), (float)(b))"),
    ("#define FPU_C_NGE_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))", "#define FPU_C_NGE_S(a, b) ps2_fclt((float)(a), (float)(b))"),
    ("#define FPU_C_LE_S(a, b) ((float)(a) <= (float)(b))", "#define FPU_C_LE_S(a, b) ps2_fcle((float)(a), (float)(b))"),
]
for old, new in reps:
    need(old, "ps2_runtime_macros.h " + old.split("(")[0])
    s = s.replace(old, new, 1)
wr(p, s)
changed.append("EE FPU compares without Inf / NaN (patch 42)")

# 43. VU0 macro-mode VCLIP as the hardware does it (fixes missing near terrain / hills in levdesrl and other
#     levels). The recompiler's VCLIPw compared x/y/z against +-w instead of +-|w|, and put "below -w" in bit 0
#     and "above +w" in bit 1 (hardware: bit 0 = x > +|w|, bit 1 = x < -|w|, bit 2/3 = y, bit 4/5 = z).
#     NuCameraClipTestExtentsVU0 returns (OR of the clip bits << 8) | AND of the clip bits; FrPlateRenderMeshOT
#     drops a terrain plate when bit 0x1000 (= clip bit 4, z > |w|) is set for any corner. With the swapped order
#     that test became "any corner in front of the near plane / behind the camera", so every plate around the
#     camera - the hills right beside the rail - was culled and only distant plates were drawn.
#     Patches the generated code in recomp_output/ and src/runner/ and the translator for future recompiles.
def _patch43():
    old_abs = "__m128 neg_ft = _mm_xor_ps(ft, _mm_castsi128_ps(_mm_set1_epi32(0x80000000))); "
    new_abs = ("ft = _mm_andnot_ps(_mm_castsi128_ps(_mm_set1_epi32(0x80000000)), ft); /* haven-local (patch 43): |w| */ "
               + old_abs)
    old_bits = ("uint32_t flags = ((lt_mask & 0x1) << 0) | ((gt_mask & 0x1) << 1) | "
                "((lt_mask & 0x2) << 1) | ((gt_mask & 0x2) << 2) | "
                "((lt_mask & 0x4) << 2) | ((gt_mask & 0x4) << 3); ")
    new_bits = ("uint32_t flags = ((gt_mask & 0x1) << 0) | ((lt_mask & 0x1) << 1) | "
                "((gt_mask & 0x2) << 1) | ((lt_mask & 0x2) << 2) | "
                "((gt_mask & 0x4) << 2) | ((lt_mask & 0x4) << 3); ")
    root = rt.resolve().parent.parent.parent
    files = 0; sites = 0
    for d in (root / "recomp_output", rt / "src/runner"):
        if not d.is_dir():
            continue
        for f in d.glob("*.cpp"):
            b = f.read_bytes()
            if b"vu0_clip_flags << 6" not in b:
                continue
            t = b.decode("utf-8", "surrogateescape")
            n = t.count(old_bits)
            if not n:
                continue
            if t.count(old_abs) != n:
                raise SystemExit("patch 43: unexpected VCLIP code in " + str(f))
            t = t.replace(old_abs, new_abs).replace(old_bits, new_bits)
            f.write_bytes(t.encode("utf-8", "surrogateescape"))
            files += 1; sites += n
    # translator (string literals split over lines)
    tp = rt.resolve().parent / "ps2xRecomp/src/lib/vu_translator.cpp"
    if tp.exists():
        t = tp.read_bytes().decode("utf-8", "surrogateescape")
        a1 = '"__m128 neg_ft = _mm_xor_ps(ft, _mm_castsi128_ps(_mm_set1_epi32(0x80000000))); "'
        b1 = ('"ft = _mm_andnot_ps(_mm_castsi128_ps(_mm_set1_epi32(0x80000000)), ft); /* haven-local (patch 43): |w| */ "'
              + a1)
        a2 = '"uint32_t flags = ((lt_mask & 0x1) << 0) | ((gt_mask & 0x1) << 1) | "'
        b2 = '"uint32_t flags = ((gt_mask & 0x1) << 0) | ((lt_mask & 0x1) << 1) | "'
        a3 = '"((lt_mask & 0x2) << 1) | ((gt_mask & 0x2) << 2) | "'
        b3 = '"((gt_mask & 0x2) << 1) | ((lt_mask & 0x2) << 2) | "'
        a4 = '"((lt_mask & 0x4) << 2) | ((gt_mask & 0x4) << 3); "'
        b4 = '"((gt_mask & 0x4) << 2) | ((lt_mask & 0x4) << 3); "'
        if "patch 43" not in t and all(x in t for x in (a1, a2, a3, a4)):
            t = t.replace(a1, b1, 1).replace(a2, b2, 1).replace(a3, b3, 1).replace(a4, b4, 1)
            tp.write_bytes(t.encode("utf-8", "surrogateescape"))
    return files, sites
_f43, _s43 = _patch43()
changed.append("VU0 VCLIP uses |w| and hardware bit order (patch 43: %d file(s), %d site(s) updated)" % (_f43, _s43))

# 44. Runtime system tables out of the game's heap. The runtime keeps RPC packets/servers, thread TLS blocks and boot
#     mode entries in guest RAM at 0x01F00000-0x01F31000. That was above the heap until patch 1 raised the heap end to
#     0x01FC0000; since then big levels load data on top of them and the runtime overwrites it. levdoom lost the end
#     of its trigger script "enable" (at 0x01F10000), so the golden triangle key could not be picked up.
#     Moved above the PS2's 32 MB (DLL homes end at 0x02126000, the PC menu tables at 0x0212C000).
p = rt / "src/lib/Kernel/Syscalls/Helpers/State.h"
s = rd(p)
_n44 = 0
for _name, _old, _new in (("kRpcPacketPoolBase", "0x01F00000", "0x02400000"),
                          ("kRpcServerPoolBase", "0x01F10000", "0x02410000"),
                          ("kTlsPoolBase", "0x01F20000", "0x02420000"),
                          ("kBootModePoolBase", "0x01F30000", "0x02430000")):
    _o = "static constexpr uint32_t %s = %s;" % (_name, _old)
    _w = "static constexpr uint32_t %s = %s; // haven-local (patch 44): was %s, inside the game heap" % (_name, _new, _old)
    if _o in s:
        s = s.replace(_o, _w, 1); _n44 += 1
    elif _w not in s:
        raise SystemExit("patch 44: %s not found in %s" % (_name, p))
if _n44:
    wr(p, s); changed.append("runtime system tables moved out of the game heap (patch 44)")

# 45. Faster VIF1/VU1 feeding (arena tower, 52-56 fps): SSE UNPACK (tools/haven_unpack.inl) and VIF1 chain buffers that
#     are reused instead of regrown every frame (havenVu1TakeBuffer in tools/haven_vu1_thread.inl).
put(rt / "src/lib/haven_unpack.inl", (tools / "haven_unpack.inl").read_bytes())
p = rt / "src/lib/ps2_vif1_interpreter.cpp"
s = rd(p)
if "havenUnpackFast" not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    _l = "            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)" + nl
    _m = "// haven-local: MPG continuation" + nl
    for _x in (_l, _m):
        if s.count(_x) != 1:
            raise SystemExit("patch 45: UNPACK code changed in %s" % p)
    s = s.replace(_m, '#include "haven_unpack.inl" // haven-local (patch 45)' + nl + _m, 1)
    s = s.replace(_l, nl.join([
        "            if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes && // haven-local (patch 45)",
        "                havenUnpackFast(m_vu1Data, data + pos, vn, vl, bytesPerVector, writeVectorCount, sourceVectorCount, cl, wl, vuAddr,",
        "                                zeroExtend, maskEnable, vif1_regs.mask, vif1_regs.mode, vif1_regs.row, vif1_regs.col))",
        "            {",
        "            }",
        "            else if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)", ""]), 1)
    wr(p, s); changed.append("SSE UNPACK (patch 45)")
p = rt / "src/lib/ps2_memory.cpp"
s = rd(p)
if "havenVu1TakeBuffer" not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    _a = "                    std::vector<uint8_t> chainBuf;" + nl
    if s.count(_a) != 1:
        raise SystemExit("patch 45: chainBuf not found in %s" % p)
    s = s.replace(_a, _a + nl.join([
        "                    if (channelBase == 0x10009000u && havenVu1Threaded()) // haven-local (patch 45)",
        "                        chainBuf = havenVu1TakeBuffer();", ""]), 1)
    wr(p, s); changed.append("VIF1 chain buffers reused (patch 45)")

# 46. Frame lock: the vblank period follows the monitor (see havenFrameLock in tools/gpu/haven_gs_gpu_glfw.inl).
p = rt / "src/lib/Kernel/EeScheduler.cpp"
s = rd(p)
if "g_havenVblankNudgeNs" not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    _a = "                              hostBase + kVBlankPeriod," + nl
    _i = s.find("#include ")
    if s.count(_a) != 1 or _i < 0:
        raise SystemExit("patch 46: vblank scheduling changed in %s" % p)
    s = s.replace(_a, "                              hostBase + kVBlankPeriod + // haven-local (patch 46)" + nl +
                  "                                  std::chrono::duration_cast<std::chrono::steady_clock::duration>(" + nl +
                  "                                      std::chrono::nanoseconds(g_havenVblankNudgeNs.load(std::memory_order_relaxed)))," + nl, 1)
    s = s[:_i] + "#include <atomic>" + nl + "#include <cstdint>" + nl + "extern std::atomic<int64_t> g_havenVblankNudgeNs; // haven-local (patch 46)" + nl + s[_i:]
    wr(p, s); changed.append("frame lock (patch 46)")

# 47. Interrupt handlers run to the end before any thread gets the CPU, as on the EE. Upstream runs a handler on top of the
#     thread it interrupted and switched threads as soon as the handler woke a more important one. Haven's vblank handler
#     keeps "inside vblank" (0x6361B4) set while it runs its callbacks; the main thread, woken half-way through, saw the
#     flag in NuPs2ScreenSwap and skipped its vblank wait: 80 game frames per 60 vblanks in light scenes (credits, title),
#     so every fourth frame was never shown and the camera jerked. PS2X_IRQ_ATOMIC=0 = old behaviour.
p = rt / "src/lib/Kernel/EeScheduler.cpp"
s = rd(p)
if "havenInsideIrq" not in s:
    nl = "\r\n" if "\r\n" in s else "\n"
    def _sub47(old, new):
        global s
        old = old.replace("\n", nl)
        if s.count(old) != 1:
            raise SystemExit("patch 47: scheduler code changed in %s: %r" % (p, old[:60]))
        s = s.replace(old, new.replace("\n", nl), 1)
    _sub47("""    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
""", """    constexpr auto kVBlankPeriod = std::chrono::microseconds(16667);
    template <class Thread>
    bool havenInsideIrq(const Thread *running) // haven-local (patch 47)
    {
        static const bool on = []
        { const char *e = std::getenv("PS2X_IRQ_ATOMIC"); return !(e && e[0] == '0'); }();
        if (!on || running == nullptr)
            return false;
        for (const auto &item : running->invocations)
            if (item.kind == GuestInvocationKind::Interrupt || item.kind == GuestInvocationKind::GsCallback ||
                item.kind == GuestInvocationKind::Alarm)
                return true;
        return false;
    }
""")
    _sub47("""    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
""", """    if (running != nullptr && !havenInsideIrq(running) && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
""")
    _sub47("""        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
""", """        if (m_rescheduleRequested && m_currentThreadId != 0 && !havenInsideIrq(currentThread()))
        {
            GuestThread *preempted = currentThread();
""")
    _sub47("""    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
""", """    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (havenInsideIrq(self))
        return; // the request stays set; it is taken once the handler has returned
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
""")
    if "#include <cstdlib>" not in s:
        _i = s.find("#include ")
        s = s[:_i] + "#include <cstdlib>" + nl + s[_i:]
    wr(p, s); changed.append("interrupt handlers run to the end (patch 47)")

# 48. F9 also saves the next 20 frames exactly as shown in the window (before the FPS counter / menus), half
#     size, to present_N/frame_XXX.ppm + times.txt. The GS replay only shows the PS2-resolution picture; this
#     shows what the PC renderer drew at the chosen render scale. PS2X_PRESENT_CAPTURE_FRAMES=N for more frames.
def _patch48():
    global s, nl
    p = rt / "src/lib/ps2_runtime.cpp"
    s = rd(p)
    nl = "\r\n" if "\r\n" in s else "\n"
    call = "            havenGsRecordArm();" + nl
    if s.count(call) != 1:
        sys.exit("apply_runtime_patches: F9 call changed - update patch 48")
    s = s.replace(call, "        {" + nl + "            havenGsRecordArm();" + nl +
                  "            havenPresentCaptureArm(); // haven-local (patch 48)" + nl + "        }" + nl, 1)
    hook = "        if (m_debugUiInitialized && m_debugUiDrawCallback)" + nl
    if s.count(hook) != 1:
        sys.exit("apply_runtime_patches: present loop changed - update patch 48")
    s = s.replace(hook, "        havenPresentCapture(); // haven-local (patch 48): the picture only, no overlays" + nl + hook, 1)
    decl = "void havenGsRecordArm(); // haven-local (gs_cpu_backend.cpp)" + nl
    if s.count(decl) != 1:
        sys.exit("apply_runtime_patches: recorder declaration changed - update patch 48")
    s = s.replace(decl, decl + L(
        "// haven-local (patch 48): F9 also saves the shown frames (see apply_runtime_patches.py).",
        'extern "C" void rlDrawRenderBatchActive(void);',
        'extern "C" { struct GLFWwindow; GLFWwindow *glfwGetCurrentContext();',
        'void glfwGetFramebufferSize(GLFWwindow *, int *, int *); void *glfwGetProcAddress(const char *); }',
        "static std::atomic<int> s_havenPresentLeft{0};",
        "static int s_havenPresentFrame = 0;",
        "static std::string s_havenPresentDir;",
        "static double s_havenPresentLast = 0.0;",
        "void havenPresentCaptureArm()",
        "{",
        "    if (s_havenPresentLeft.load() > 0)",
        "        return;",
        "    s_havenPresentDir.clear();",
        "    for (int i = 1; i < 1000 && s_havenPresentDir.empty(); ++i)",
        "    {",
        '        const std::string d = "present_" + std::to_string(i);',
        "        std::error_code ec;",
        "        if (!std::filesystem::exists(d, ec) && std::filesystem::create_directories(d, ec))",
        "            s_havenPresentDir = d;",
        "    }",
        "    if (s_havenPresentDir.empty())",
        "        return;",
        "    s_havenPresentFrame = 0;",
        "    s_havenPresentLast = 0.0;",
        '    const char *v = std::getenv("PS2X_PRESENT_CAPTURE_FRAMES");',
        "    s_havenPresentLeft.store(v ? std::max(1, std::atoi(v)) : 20);",
        '    std::fprintf(stderr, "[haven-present] F9: saving the next %d shown frames to %s\\n",',
        "                 s_havenPresentLeft.load(), s_havenPresentDir.c_str());",
        "}",
        "static void havenPresentCapture()",
        "{",
        "    if (s_havenPresentLeft.load(std::memory_order_relaxed) <= 0)",
        "        return;",
        "    rlDrawRenderBatchActive(); // the frame texture is still queued in raylib's batch",
        "    // Use the physical back buffer. Raylib applies desktop DPI again in borderless mode.",
        "    int w = 0, h = 0;",
        "    if (auto *window = glfwGetCurrentContext()) glfwGetFramebufferSize(window, &w, &h);",
        "    using Read = void (*)(int,int,int,int,unsigned,unsigned,void *);",
        '    static Read read = reinterpret_cast<Read>(glfwGetProcAddress("glReadPixels"));',
        "    if (!read || w < 2 || h < 2) { s_havenPresentLeft.store(0); return; }",
        "    std::vector<uint8_t> px(size_t(w) * h * 4);",
        "    read(0, 0, w, h, 0x1908u, 0x1401u, px.data()); // RGBA, unsigned byte",
        "    const double now = GetTime();",
        "    const int index = ++s_havenPresentFrame;",
        "    const double gapMs = s_havenPresentLast > 0.0 ? (now - s_havenPresentLast) * 1000.0 : 0.0;",
        "    s_havenPresentLast = now;",
        "    if (s_havenPresentLeft.fetch_sub(1) == 1)",
        '        std::fprintf(stderr, "[haven-present] saved %d frames to %s\\n", index, s_havenPresentDir.c_str());',
        "    const std::string dir = s_havenPresentDir;",
        "    std::thread([px = std::move(px), w, h, dir, index, gapMs]() {",
        "        const int w2 = w / 2, h2 = h / 2;",
        "        std::vector<uint8_t> out(size_t(w2) * h2 * 3);",
        "        for (int y = 0; y < h2; ++y)",
        "            for (int x = 0; x < w2; ++x)",
        "            {",
        "                const uint8_t *a = &px[(size_t(h - 2 - 2 * y) * w + 2 * x) * 4];",
        "                const uint8_t *b = a + size_t(w) * 4;",
        "                uint8_t *o = &out[(size_t(y) * w2 + x) * 3];",
        "                for (int c = 0; c < 3; ++c)",
        "                    o[c] = static_cast<uint8_t>((a[c] + a[4 + c] + b[c] + b[4 + c] + 2) / 4);",
        "            }",
        "        char name[512];",
        '        std::snprintf(name, sizeof(name), "%s/frame_%03d.ppm", dir.c_str(), index);',
        '        if (FILE *f = std::fopen(name, "wb"))',
        "        {",
        '            std::fprintf(f, "P6 %d %d 255\\n", w2, h2);',
        "            std::fwrite(out.data(), 1, out.size(), f);",
        "            std::fclose(f);",
        "        }",
        '        std::snprintf(name, sizeof(name), "%s/times.txt", dir.c_str());',
        '        if (FILE *f = std::fopen(name, "a"))',
        "        {",
        '            std::fprintf(f, "frame %03d window %dx%d gap %.2f ms\\n", index, w, h, gapMs);',
        "            std::fclose(f);",
        "        }",
        "    }).detach();",
        "}",
        "") + nl)
    for inc in ("#include <filesystem>", "#include <thread>", "#include <atomic>", "#include <string>", "#include <vector>", "#include <cstdio>"):
        if inc not in s:
            _i = s.find("#include ")
            s = s[:_i] + inc + nl + s[_i:]
    wr(p, s); changed.append("F9 also saves the shown frames (patch 48)")
_patch48()

# 49. NuCameraSetEx (0x114c90) builds the side planes of the view (0x61E1A0: NuCameraClipTestSphere and the planet
#     sea / ground sphere) with the aspect read again from the caller's camera (0x1153d0, $s6), while everything else
#     uses the global copy ($s4 = 0x37B240). The widescreen hook puts the caller's 4:3 aspect back when the function
#     returns - also when it only suspends at an EE checkpoint and goes on later - so these planes could stay 4:3 and
#     things vanished at the left / right edges. Read the aspect from the global copy there as well (same value).
def _patch49():
    root = rt.resolve().parent.parent.parent
    old = "READ32(ADD32(GPR_U32(ctx, 22), 68))"
    new = "READ32(ADD32(GPR_U32(ctx, 20), 68)) /* haven-local (patch 49) */"
    files = 0
    for d in (root / "recomp_output", rt / "src/runner"):
        f = d / "NuCameraSetEx_0x114c90.cpp"
        if not f.exists():
            continue
        t = f.read_bytes().decode("utf-8", "surrogateescape")
        i = t.find("// 0x1153d0:")
        j = t.find("// 0x1153d4:")
        if i < 0 or j < i:
            raise SystemExit("patch 49: 0x1153d0 not found in " + str(f))
        part = t[i:j]
        if "patch 49" in part:
            continue
        if part.count(old) != 1:
            raise SystemExit("patch 49: unexpected code in " + str(f))
        f.write_bytes((t[:i] + part.replace(old, new) + t[j:]).encode("utf-8", "surrogateescape"))
        files += 1
    return files
changed.append("camera side planes use the widescreen aspect (patch 49: %d file(s) updated)" % _patch49())

# 50. Planet terrain: room for 256 plates instead of 128, so every plate on the visible side can be drawn from space (the
#     game draws the nearest 92 and the rim pops in and out). The tables move to the kernel area below 1 MB, which nothing
#     uses here (the runtime's syscall mirror ends at 0x80000), so the game's own heap layout does not change. The number of
#     plates asked for is set by havenVisiblePlatesHook (tools/haven_view_distance_hooks.inl).
#       0xA0000 plate pool 256*0x178   0xB8000 selection nodes 256*16   0xB9000 two id lists 256*4
#       0xB9800 selected plates        0xB9C00 render list              0xBA000 matrices 256*64
#       0xBE000 draw pointers          0xBE400/500/600 index lists      0xC0000 frame pool 288*0x50
_P50 = {
    "FrPlateInit_0x21e1f8.cpp": [
        (0x21e2c0, "READ32(ADD32(GPR_U32(ctx, 16), 0))", "0x0A0000u"),
        (0x21e2d4, "ADD32(GPR_U32(ctx, 0), 128)", "256")],
    "FrameInit_0x21a168.cpp": [
        (0x21a1d0, "READ32(ADD32(GPR_U32(ctx, 16), 0))", "0x0C0000u"),
        (0x21a1d4, "ADD32(GPR_U32(ctx, 0), 156)", "288")],
    "InsertVisiablePlate_0x226820.cpp": [
        (0x2268b8, "(int64_t)(int32_t)128)", "(int64_t)(int32_t)256)"),
        (0x2268cc, "ADD32(GPR_U32(ctx, 2), 4294938304)", "0x0B8000u")],
    "FrPlanetUpdatePlates_0x21bba8.cpp": [
        (0x21bce8, "SLL32(GPR_U32(ctx, 2), 9)", "SLL32(GPR_U32(ctx, 2), 10)"),
        (0x21bcec, "ADD32(GPR_U32(ctx, 4), 18384)", "0x0B9000u"),
        (0x21bd94, "ADD32(GPR_U32(ctx, 2), 1480)", "0x0B9800u"),
        (0x21bdbc, "ADD32(GPR_U32(ctx, 4), 18384)", "0x0B9000u"),
        (0x21bdc4, "SLL32(GPR_U32(ctx, 6), 9)", "SLL32(GPR_U32(ctx, 6), 10)"),
        (0x21bdf8, "ADD32(GPR_U32(ctx, 2), 1480)", "0x0B9800u")],
    "FrPlanetUpdatePlatesBG_0x21e190.cpp": [
        (0x21e1ac, "SLL32(GPR_U32(ctx, 3), 9)", "SLL32(GPR_U32(ctx, 3), 10)"),
        (0x21e1b4, "ADD32(GPR_U32(ctx, 4), 18384)", "0x0B9000u")],
    "FrPlanetClose_0x21dc70.cpp": [(0x21dcd4, "ADD32(GPR_U32(ctx, 2), 1480)", "0x0B9800u")],
    "FrPlateUpdate_0x21e708.cpp": [(0x21ea60, "ADD32(GPR_U32(ctx, 2), 8440)", "0x0B9C00u")],
    "FrSurfaceUpdate_0x224068.cpp": [(0x2243cc, "ADD32(GPR_U32(ctx, 3), 8440)", "0x0B9C00u")],
    "FrPlateRenderMeshOT_0x21f320.cpp": [
        (0x21f4f8, "ADD32(GPR_U32(ctx, 2), 8440)", "0x0B9C00u"),
        (0x2203a8, "ADD32(GPR_U32(ctx, 2), 8440)", "0x0B9C00u"),  # second pass: the level scenery standing on each plate
        (0x2204e0, "ADD32(GPR_U32(ctx, 2), 8440)", "0x0B9C00u"),  # third pass over the same list
        (0x21f3c0, "ADD32(GPR_U32(ctx, 22), 1280)", "0x0BA000u"),
        (0x21f3c8, "ADD32(GPR_U32(ctx, 22), 9472)", "0x0BE000u"),
        (0x21f3d0, "ADD32(GPR_U32(ctx, 22), 9984)", "0x0BE400u"),
        (0x21f3d4, "ADD32(GPR_U32(ctx, 22), 10112)", "0x0BE500u"),
        (0x21f3d8, "ADD32(GPR_U32(ctx, 22), 10240)", "0x0BE600u")],
}
def _patch50():
    import re
    root = rt.resolve().parent.parent.parent
    files = 0
    for d in (root / "recomp_output", rt / "src/runner"):
        for name, edits in _P50.items():
            f = d / name
            if not f.exists():
                continue
            t = f.read_bytes().decode("utf-8", "surrogateescape")
            before = t
            for addr, old, new in edits:
                n = 0
                # the instruction, and its second copy where it is a delay slot that is also a branch target
                for m in reversed(list(re.finditer(r"// 0x%x: [^\n]*\n" % addr, t))):
                    j = t.find("// 0x", m.end())
                    end = j if j > 0 else len(t)
                    if t.find(new + " /* haven-local (patch 50) */", m.end(), end) >= 0:
                        n += 1  # already done
                        continue
                    k = t.find(old, m.end(), end)
                    if k >= 0:
                        t = t[:k] + new + " /* haven-local (patch 50) */" + t[k + len(old):]
                        n += 1
                if n == 0:
                    raise SystemExit("patch 50: 0x%x not found in %s" % (addr, f))
            if t == before:
                continue
            f.write_bytes(t.encode("utf-8", "surrogateescape"))
            files += 1
    return files
changed.append("planet terrain tables hold 256 plates (patch 50: %d file(s) updated)" % _patch50())

# 51. VU MAX / MINI keep the raw bits (no denormal flush), reference engine; the fast engine has havenMinMax4. Land seen from
#     space went see-through in stripes while the near terrain faded in: its alpha goes through MAX as an integer.
def _patch51():
    p = rt / "src/lib/vu/ps2_vu1_upper.cpp"
    t = rd(p)
    if "haven-local (patch 51)" in t:
        return
    nl = "\r\n" if "\r\n" in t else "\n"
    def sub(a, b):
        nonlocal t
        if t.count(a) != 1:
            raise SystemExit("patch 51: ps2_vu1_upper.cpp changed - update this script: " + a)
        t = t.replace(a, b)
    sub("    int32_t vuFloatToInt(float value, float scale)",
        nl.join(["    // haven-local (patch 51): MAX / MINI compare raw bits as sign + magnitude and pass them on unchanged",
                 "    float vuMinMax(float a, float b, bool wantMax)",
                 "    {",
                 "        int32_t x, y;",
                 "        std::memcpy(&x, &a, 4);",
                 "        std::memcpy(&y, &b, 4);",
                 "        const bool above = (x > y) != (x < 0 && y < 0);",
                 "        return above == wantMax ? a : b;",
                 "    }", "", "    int32_t vuFloatToInt(float value, float scale)"]))
    raw = "m_state.vf[fs][c], "
    for sign, want in ((">", "true"), ("<", "false")):
        sub("result[c] = (vs[c] %s bc) ? vs[c] : bc;" % sign, "result[c] = vuMinMax(%sm_state.vf[ft][op & 3], %s);" % (raw, want))
        sub("result[c] = (vs[c] %s i) ? vs[c] : i;" % sign, "result[c] = vuMinMax(%sm_state.i, %s);" % (raw, want))
        sub("result[c] = (vs[c] %s vt[c]) ? vs[c] : vt[c];" % sign, "result[c] = vuMinMax(%sm_state.vf[ft][c], %s);" % (raw, want))
    wr(p, t)
    changed.append("VU MAX/MINI keep raw bits (patch 51)")
_patch51()

# 52. HDR output (PC SETTINGS -> HDR): tools/haven_hdr.cpp turns the finished picture into HDR on its way to the screen.
#     2D text / dials / menus carry a tag (haven_widescreen.inl) so that only the 3D scene gets brighter highlights.
def _patch52():
    put(rt / "include/haven_hdr.h", (tools / "haven_hdr.h").read_bytes())
    put(rt / "src/lib/Kernel/haven_hdr.cpp", (tools / "haven_hdr.cpp").read_bytes()) # this folder is built as a whole
    def edit(rel, subs):
        p = rt / rel
        t = rd(p)
        if "(patch 52)" in t:
            return
        nl = "\r\n" if "\r\n" in t else "\n"
        for a, b in subs:
            a, b = a.replace("\n", nl), b.replace("\n", nl)
            if t.count(a) != 1:
                raise SystemExit("patch 52: %s changed - update this script: %s" % (rel, a[:80]))
            t = t.replace(a, b)
        wr(p, t)
    edit("include/runtime/gs/gs_types.h", [
        ("    bool linearFilter = false;\n};\n", "    bool linearFilter = false;\n    bool havenHud = false; // haven-local (patch 52): 2D text / dial / menu\n};\n")])
    edit("include/runtime/gs/gs_frontend.h", [
        ("    uint8_t m_curFog = 0;\n", "    uint8_t m_curFog = 0;\n    bool m_havenHud = false; // haven-local (patch 52)\n")])
    edit("src/lib/gs/gs_frontend.cpp", [
        ("void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)\n{\n",
         "void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)\n{\n"
         "    m_havenHud = (hi >> 48) == 0x4855u; // haven-local (patch 52): tag from haven_widescreen.inl\n"),
        ("    batch.state.prim = m_prim;\n    batch.state.texa = m_texa;\n",
         "    batch.state.prim = m_prim;\n    batch.state.havenHud = m_havenHud;\n    batch.state.texa = m_texa;\n")])
    edit("src/lib/ps2_runtime.cpp", [
        ("        BeginDrawing();\n        ClearBackground(BLACK);\n        const float srcWidth",
         "        BeginDrawing();\n        const bool havenHdr = havenHdrFrameBegin(GetWindowHandle()); // haven-local (patch 52)\n"
         "        ClearBackground(BLACK);\n        const float srcWidth"),
        ("        havenPresentCapture(); // haven-local (patch 48): the picture only, no overlays\n",
         "        havenPresentCapture(); // haven-local (patch 48): the picture only, no overlays\n"
         "        if (havenHdr)\n        {\n            rlDrawRenderBatchActive();\n            havenHdrPictureDone();\n        }\n"),
        ("            m_debugUiDrawCallback(*this, m_debugUiUserData);\n        }\n        EndDrawing();\n",
         "            m_debugUiDrawCallback(*this, m_debugUiUserData);\n        }\n"
         "        if (havenHdr)\n        {\n            rlDrawRenderBatchActive();\n"
         "            havenHdrFrameEnd(dstRect.x / screenWidth, dstRect.y / screenHeight,\n"
         "                             (dstRect.x + dstRect.width) / screenWidth, (dstRect.y + dstRect.height) / screenHeight);\n"
         "        }\n        EndDrawing();\n")])
    changed.append("HDR output (patch 52)")
_patch52()

n_written = _flush()
print("  runtime patches:", ", ".join(changed) if changed else "none")
print("  files updated on disk:", n_written)
