#!/usr/bin/env python3
"""Static recompiler for PS2 IOP modules (IRX, MIPS R3000) -> C++.

Haven-local (#9, native sound). Turns an IRX that has a symbol table (NUSOUND2.IRX does) into one C++
include file: the relocated module image, one C++ function per MIPS function, a dispatcher for
indirect calls, and the symbol addresses. Imports (libsd, cdvdman, thbase, ...) become calls to
host functions `hle_<library>_<name>(IopCpu&)` that the including file has to provide.

usage: irx_recomp.py <module.irx> <base address hex> <out.inl> [prefix]

The generated code needs, from the including file (see tools/haven_native_sound.inl):
  struct IopCpu { uint32_t r[32]; uint32_t hi, lo; };
  uint8_t  *IOP_RAM;           // 2 MB
  uint32_t iopLoad32(uint32_t a) ... (inline helpers below are generated as macros on IOP_RAM)
  void hle_<lib>_<func>(IopCpu &c) for every import
  void iopBadJump(uint32_t from, uint32_t to)
"""
import struct, sys

R = ["zero","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3","t4","t5","t6","t7",
     "s0","s1","s2","s3","s4","s5","s6","s7","t8","t9","k0","k1","gp","sp","fp","ra"]


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


class Irx:
    def __init__(self, path):
        d = open(path, 'rb').read()
        self.d = d
        shoff, = struct.unpack_from('<I', d, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 0x2e)
        self.sh = [struct.unpack_from('<IIIIIIIIII', d, shoff + i * shentsize) for i in range(shnum)]
        strtab = self.sh[shstrndx]

        def nm(o, tab):
            e = d.index(b'\0', tab[4] + o)
            return d[tab[4] + o:e].decode('latin1')
        self.names = [nm(h[0], strtab) for h in self.sh]
        self.sec = {n: (i, h) for i, (n, h) in enumerate(zip(self.names, self.sh))}
        # image: every allocated section at its address
        end = 0
        for n, h in zip(self.names, self.sh):
            if h[2] & 2:  # SHF_ALLOC
                end = max(end, h[3] + h[5])
        self.size = end
        img = bytearray(end)
        for n, h in zip(self.names, self.sh):
            if (h[2] & 2) and h[1] != 8:  # not NOBITS
                img[h[3]:h[3] + h[5]] = d[h[4]:h[4] + h[5]]
        self.img = img
        # symbols
        self.syms = []
        for n, h in zip(self.names, self.sh):
            if h[1] == 2:
                link = self.sh[h[6]]
                for o in range(h[4], h[4] + h[5], 16):
                    st_name, val, size, info, other, shndx = struct.unpack_from('<IIIBBH', d, o)
                    name = nm(st_name, link)
                    self.syms.append((name, val, size, info & 0xf, shndx))
        # iopmod header: module name / gp / text size etc.
        i, h = self.sec['.iopmod']
        self.iopmod = struct.unpack_from('<IIIIIIH', d, h[4])

    def relocate(self, base):
        """Apply every REL section with load base `base`; returns relocated image (bytearray)."""
        img = bytearray(self.img)
        for n, h in zip(self.names, self.sh):
            if h[1] != 9:
                continue
            target = self.sh[h[7]]
            rels = [struct.unpack_from('<II', self.d, h[4] + i) for i in range(0, h[5], 8)]
            pending_hi = []
            for off, info in rels:
                typ = info & 0xff
                a = target[3] + off if False else off  # IRX: offsets are already image offsets
                w, = struct.unpack_from('<I', img, a)
                if typ == 2:      # R_MIPS_32
                    w = (w + base) & 0xffffffff
                    struct.pack_into('<I', img, a, w)
                elif typ == 4:    # R_MIPS_26
                    tgt = ((w & 0x3ffffff) << 2) + base
                    w = (w & 0xfc000000) | ((tgt >> 2) & 0x3ffffff)
                    struct.pack_into('<I', img, a, w)
                elif typ == 5:    # R_MIPS_HI16 (paired with the next LO16)
                    pending_hi.append(a)
                elif typ == 6:    # R_MIPS_LO16
                    lo = sx16(w & 0xffff)
                    for ha in pending_hi:
                        hw, = struct.unpack_from('<I', img, ha)
                        ahl = ((hw & 0xffff) << 16) + lo
                        v = (ahl + base) & 0xffffffff
                        hw = (hw & 0xffff0000) | (((v + 0x8000) >> 16) & 0xffff)
                        struct.pack_into('<I', img, ha, hw)
                    pending_hi = []
                    v = (lo + base) & 0xffff
                    w = (w & 0xffff0000) | v
                    struct.pack_into('<I', img, a, w)
                elif typ == 0:
                    pass
                else:
                    raise SystemExit(f"unsupported relocation type {typ} at 0x{a:x}")
            if pending_hi:
                raise SystemExit("HI16 relocation without LO16")
        return img

    def rel_targets(self, secname):
        """R_MIPS_32 relocations in a section -> list of (image offset, relocated value-before-base)."""
        out = []
        for n, h in zip(self.names, self.sh):
            if h[1] == 9 and self.names[h[7]] == secname:
                for i in range(0, h[5], 8):
                    off, info = struct.unpack_from('<II', self.d, h[4] + i)
                    if info & 0xff == 2:
                        out.append((off, struct.unpack_from('<I', self.img, off)[0]))
        return out


def imports(irx):
    """Import stubs: (stub address, library, function index)."""
    i, text = irx.sec['.text']
    out = []
    a = text[3]
    end = text[3] + text[5]
    lib = None
    while a < end:
        w, = struct.unpack_from('<I', irx.img, a)
        if w == 0x41e00000:
            lib = irx.img[a + 12:a + 20].rstrip(b'\0').decode()
            a += 20
            continue
        if lib and w == 0x03e00008:
            w2, = struct.unpack_from('<I', irx.img, a + 4)
            out.append((a, lib, w2 & 0xffff))
            a += 8
            continue
        if lib and w == 0:
            lib = None
        a += 4
    return out


# Known import names (library, index) -> name. Only what IOP sound drivers use; unknown ones get
# hle_<lib>_<index> and must be added by the including file.
KNOWN = {
    ('libsd', 2): 'sceSdQuit', ('libsd', 4): 'sceSdInit', ('libsd', 5): 'sceSdSetParam', ('libsd', 6): 'sceSdGetParam',
    ('libsd', 7): 'sceSdSetSwitch', ('libsd', 8): 'sceSdGetSwitch', ('libsd', 9): 'sceSdSetAddr', ('libsd', 10): 'sceSdGetAddr',
    ('libsd', 11): 'sceSdSetCoreAttr', ('libsd', 12): 'sceSdGetCoreAttr', ('libsd', 13): 'sceSdNote2Pitch',
    ('libsd', 14): 'sceSdPitch2Note', ('libsd', 15): 'sceSdProcBatch', ('libsd', 16): 'sceSdProcBatchEx',
    ('libsd', 17): 'sceSdVoiceTrans', ('libsd', 18): 'sceSdBlockTrans', ('libsd', 19): 'sceSdVoiceTransStatus',
    ('libsd', 20): 'sceSdBlockTransStatus', ('libsd', 21): 'sceSdSetTransCallback', ('libsd', 22): 'sceSdSetIRQCallback',
    ('libsd', 23): 'sceSdSetEffectAttr', ('libsd', 24): 'sceSdGetEffectAttr', ('libsd', 25): 'sceSdClearEffectWorkArea',
    ('libsd', 26): 'sceSdSetTransIntrHandler', ('libsd', 27): 'sceSdSetSpu2IntrHandler',
    ('cdvdman', 4): 'sceCdInit', ('cdvdman', 5): 'sceCdStandby', ('cdvdman', 6): 'sceCdRead', ('cdvdman', 7): 'sceCdSeek',
    ('cdvdman', 8): 'sceCdGetError', ('cdvdman', 10): 'sceCdSearchFile', ('cdvdman', 11): 'sceCdSync',
    ('cdvdman', 12): 'sceCdGetDiskType', ('cdvdman', 13): 'sceCdDiskReady', ('cdvdman', 37): 'sceCdCallback',
    ('cdvdman', 75): 'sceCdMmode',
    ('sysmem', 4): 'AllocSysMemory', ('sysmem', 5): 'FreeSysMemory', ('sysmem', 7): 'QueryMaxFreeMemSize',
    ('sysmem', 8): 'QueryTotalFreeMemSize',
    ('intrman', 17): 'CpuSuspendIntr', ('intrman', 18): 'CpuResumeIntr',
    ('ioman', 4): 'open', ('ioman', 5): 'close', ('ioman', 6): 'read', ('ioman', 7): 'write', ('ioman', 8): 'lseek',
    ('sifcmd', 14): 'sceSifInitRpc', ('sifcmd', 17): 'sceSifRegisterRpc', ('sifcmd', 19): 'sceSifSetRpcQueue',
    ('sifcmd', 22): 'sceSifRpcLoop',
    ('sifman', 5): 'sceSifInit', ('sifman', 7): 'sceSifSetDma', ('sifman', 8): 'sceSifDmaStat',
    ('sifman', 29): 'sceSifCheckInit',
    ('stdio', 4): 'printf',
    ('sysclib', 12): 'memcpy', ('sysclib', 14): 'memset', ('sysclib', 20): 'strcat', ('sysclib', 23): 'strcpy',
    ('sysclib', 27): 'strlen', ('sysclib', 29): 'strncmp', ('sysclib', 34): 'strstr',
    ('thbase', 4): 'CreateThread', ('thbase', 5): 'DeleteThread', ('thbase', 6): 'StartThread', ('thbase', 20): 'GetThreadId',
    ('thbase', 33): 'DelayThread', ('thbase', 39): 'USec2SysClock',
    ('thsemap', 4): 'CreateSema', ('thsemap', 5): 'DeleteSema', ('thsemap', 6): 'SignalSema', ('thsemap', 7): 'iSignalSema',
    ('thsemap', 8): 'WaitSema', ('thsemap', 9): 'PollSema',
    ('timrman', 4): 'AllocHardTimer', ('timrman', 20): 'SetTimerHandler', ('timrman', 22): 'SetupHardTimer',
    ('timrman', 23): 'StartHardTimer', ('timrman', 24): 'StopHardTimer',
}


def gen(path, base, out, prefix):
    irx = Irx(path)
    img = irx.relocate(base)
    word = lambda a: struct.unpack_from('<I', img, a)[0]
    ti, text = irx.sec['.text']
    stubs = imports(irx)
    stub_at = {a: (lib, idx) for a, lib, idx in stubs}
    code_end = min(a for a, _, _ in stubs) if stubs else text[3] + text[5]
    # the import table starts with its header 4 words before the first stub
    hdrs = [a for a in range(text[3], text[3] + text[5], 4) if word(a) == 0x41e00000]
    if hdrs:
        code_end = min(code_end, min(hdrs))

    funcs = sorted(set((v, n) for n, v, s, t, shn in irx.syms if t == 2 and v < code_end))
    names = {}
    for v, n in funcs:
        names.setdefault(v, n)
    starts = sorted(names)
    fext = {}
    for i, v in enumerate(starts):
        fext[v] = (starts[i + 1] if i + 1 < len(starts) else code_end)

    # jump-table targets: R_MIPS_32 values in rodata that point into code
    jt = sorted(set(val for off, val in irx.rel_targets('.rodata') if val < code_end))

    def fname(a):
        return f"F_{a + base:x}_{names[a]}"

    def hle_name(a):
        lib, idx = stub_at[a]
        return f"hle_{lib}_{KNOWN.get((lib, idx), str(idx))}"

    o = []
    o.append("// GENERATED by tools/irx_recomp.py - do not edit.")
    o.append(f"// Source: {path.split('/')[-1]}  base=0x{base:x}  image=0x{irx.size:x} bytes")
    o.append("// haven-local (#9 native sound): MIPS R3000 IOP module recompiled to C++.")
    o.append("")
    o.append(f"namespace {prefix} {{")
    o.append(f"constexpr uint32_t kBase = 0x{base:x}u;")
    o.append(f"constexpr uint32_t kImageSize = 0x{irx.size:x}u;")
    # symbols
    seen = set()
    for n, v, s, t, shn in sorted(irx.syms, key=lambda x: x[1]):
        if not n or n in seen or t in (3, 4) or not n.replace('_', 'a').isalnum() or n[0].isdigit():
            continue
        if n.startswith(('gcc2_', '__gnu_')):
            continue
        seen.add(n)
        o.append(f"constexpr uint32_t kSym_{n} = 0x{(v + base) & 0xffffffff:x}u;")
    # image (relocated). NOBITS (bss) part is zero.
    nb = max(h[3] + h[5] for n2, h in zip(irx.names, irx.sh) if (h[2] & 2) and h[1] != 8)
    o.append(f"constexpr uint32_t kImageInitSize = 0x{nb:x}u;")
    o.append("alignas(16) static const uint8_t kImage[] = {")
    for i in range(0, nb, 32):
        o.append("  " + ",".join(f"0x{b:02x}" for b in img[i:i + 32]) + ",")
    o.append("};")
    o.append("")
    # forward declarations
    for a in starts:
        o.append(f"static void {fname(a)}(IopCpu &c);")
    o.append("static void dispatch(IopCpu &c, uint32_t addr);")
    o.append("")

    def reg(n):
        return "0u" if n == 0 else f"c.r[{n}]"

    def setr(n, expr):
        return "" if n == 0 else f"c.r[{n}] = {expr};"

    def translate(fa, fe):
        lines = []
        targets = set()
        has_table = False
        # pass 1: branch targets
        for a in range(fa, fe, 4):
            w = word(a)
            op = w >> 26
            if op in (1, 4, 5, 6, 7):
                t = a + 4 + sx16(w & 0xffff) * 4
                targets.add(t)
            elif op == 2:
                t = (((a + base) & 0xf0000000) | ((w & 0x3ffffff) << 2)) - base
                targets.add(t)
            elif op == 0 and (w & 63) == 8 and ((w >> 21) & 31) != 31:
                has_table = True
        tbl = [t for t in jt if fa <= t < fe] if has_table else []
        targets |= set(tbl)

        def simple(a, w):
            """Non-control-flow instruction -> C++ statement."""
            op = w >> 26
            rs = (w >> 21) & 31; rt = (w >> 16) & 31; rd = (w >> 11) & 31; sa = (w >> 6) & 31
            fn = w & 63; imm = w & 0xffff; si = sx16(imm)
            S, T = reg(rs), reg(rt)
            if w == 0:
                return ""
            if op == 0:
                if fn == 0: return setr(rd, f"{T} << {sa}")
                if fn == 2: return setr(rd, f"{T} >> {sa}")
                if fn == 3: return setr(rd, f"(uint32_t)((int32_t){T} >> {sa})")
                if fn == 4: return setr(rd, f"{T} << ({S} & 31)")
                if fn == 6: return setr(rd, f"{T} >> ({S} & 31)")
                if fn == 7: return setr(rd, f"(uint32_t)((int32_t){T} >> ({S} & 31))")
                if fn == 12: return f"iopSyscall(c, 0x{a + base:x}u);"
                if fn == 13: return f"iopBreak(c, 0x{a + base:x}u);"
                if fn == 16: return setr(rd, "c.hi")
                if fn == 17: return f"c.hi = {S};"
                if fn == 18: return setr(rd, "c.lo")
                if fn == 19: return f"c.lo = {S};"
                if fn == 24: return f"{{ int64_t p = (int64_t)(int32_t){S} * (int64_t)(int32_t){T}; c.lo = (uint32_t)p; c.hi = (uint32_t)((uint64_t)p >> 32); }}"
                if fn == 25: return f"{{ uint64_t p = (uint64_t){S} * (uint64_t){T}; c.lo = (uint32_t)p; c.hi = (uint32_t)(p >> 32); }}"
                if fn == 26: return f"iopDiv(c, {S}, {T});"
                if fn == 27: return f"iopDivu(c, {S}, {T});"
                if fn in (32, 33): return setr(rd, f"{S} + {T}")
                if fn in (34, 35): return setr(rd, f"{S} - {T}")
                if fn == 36: return setr(rd, f"{S} & {T}")
                if fn == 37: return setr(rd, f"{S} | {T}")
                if fn == 38: return setr(rd, f"{S} ^ {T}")
                if fn == 39: return setr(rd, f"~({S} | {T})")
                if fn == 42: return setr(rd, f"((int32_t){S} < (int32_t){T}) ? 1u : 0u")
                if fn == 43: return setr(rd, f"({S} < {T}) ? 1u : 0u")
                raise SystemExit(f"unhandled special {fn} at 0x{a:x}")
            if op in (8, 9): return setr(rt, f"{S} + 0x{si & 0xffffffff:x}u")
            if op == 10: return setr(rt, f"((int32_t){S} < {si}) ? 1u : 0u")
            if op == 11: return setr(rt, f"({S} < 0x{si & 0xffffffff:x}u) ? 1u : 0u")
            if op == 12: return setr(rt, f"{S} & 0x{imm:x}u")
            if op == 13: return setr(rt, f"{S} | 0x{imm:x}u")
            if op == 14: return setr(rt, f"{S} ^ 0x{imm:x}u")
            if op == 15: return setr(rt, f"0x{imm << 16:x}u")
            ea = f"{S} + 0x{si & 0xffffffff:x}u"
            if op == 32: return setr(rt, f"(uint32_t)(int32_t)(int8_t)IOP_LB({ea})")
            if op == 33: return setr(rt, f"(uint32_t)(int32_t)(int16_t)IOP_LH({ea})")
            if op == 34: return setr(rt, f"iopLWL({ea}, {T})")
            if op == 35: return setr(rt, f"IOP_LW({ea})")
            if op == 36: return setr(rt, f"(uint32_t)IOP_LB({ea})")
            if op == 37: return setr(rt, f"(uint32_t)IOP_LH({ea})")
            if op == 38: return setr(rt, f"iopLWR({ea}, {T})")
            if op == 40: return f"IOP_SB({ea}, (uint8_t){T});"
            if op == 41: return f"IOP_SH({ea}, (uint16_t){T});"
            if op == 42: return f"iopSWL({ea}, {T});"
            if op == 43: return f"IOP_SW({ea}, {T});"
            if op == 46: return f"iopSWR({ea}, {T});"
            if op == 16: return f"iopCop0(c, 0x{w:08x}u);"
            raise SystemExit(f"unhandled opcode {op} at 0x{a:x} ({w:08x})")

        def call_to(t, ret):
            """Code for a call to image offset t."""
            if t in stub_at:
                return f"c.r[31] = 0x{ret + base:x}u; {hle_name(t)}(c);"
            if t in names:
                return f"c.r[31] = 0x{ret + base:x}u; {fname(t)}(c);"
            return f"c.r[31] = 0x{ret + base:x}u; dispatch(c, 0x{t + base:x}u);"

        def goto(t):
            if fa <= t < fe:
                return f"goto L_{t:x};"
            # branch/jump out of this function: tail call
            if t in stub_at:
                return f"{{ {hle_name(t)}(c); return; }}"
            if t in names:
                return f"{{ {fname(t)}(c); return; }}"
            return f"{{ dispatch(c, 0x{t + base:x}u); return; }}"

        a = fa
        while a < fe:
            w = word(a)
            if a in targets:
                lines.append(f"L_{a:x}:")
            op = w >> 26
            rs = (w >> 21) & 31; rt = (w >> 16) & 31; rd = (w >> 11) & 31; fn = w & 63
            is_branch = op in (1, 2, 3, 4, 5, 6, 7) or (op == 0 and fn in (8, 9))
            if not is_branch:
                s = simple(a, w)
                if s:
                    lines.append("    " + s)
                a += 4
                continue
            # control flow with delay slot
            slot_a = a + 4
            slot_w = word(slot_a) if slot_a < fe else 0
            if slot_a in targets:
                raise SystemExit(f"branch target inside delay slot at 0x{slot_a:x}")
            ds = simple(slot_a, slot_w) if slot_a < fe else ""
            if slot_w >> 26 in (1, 2, 3, 4, 5, 6, 7) or (slot_w >> 26 == 0 and (slot_w & 63) in (8, 9) and slot_w):
                raise SystemExit(f"branch in delay slot at 0x{slot_a:x}")
            S, T = reg(rs), reg(rt)
            if op in (4, 5, 6, 7) or op == 1:
                t = a + 4 + sx16(w & 0xffff) * 4
                if op == 4:
                    cond = "true" if rs == rt else f"{S} == {T}"
                elif op == 5:
                    cond = f"{S} != {T}"
                elif op == 6:
                    cond = f"(int32_t){S} <= 0"
                elif op == 7:
                    cond = f"(int32_t){S} > 0"
                else:
                    if rt in (0, 16):
                        cond = f"(int32_t){S} < 0"
                    elif rt in (1, 17):
                        cond = f"(int32_t){S} >= 0"
                    else:
                        raise SystemExit(f"unhandled regimm {rt} at 0x{a:x}")
                link = (op == 1 and rt in (16, 17))
                if link:
                    lines.append(f"    {{ const bool cnd = {cond}; c.r[31] = 0x{a + 8 + base:x}u; {ds} if (cnd) {{ {call_to(t, a + 8)} }} }}")
                elif cond == "true":
                    lines.append(f"    {{ {ds} {goto(t)} }}")
                else:
                    lines.append(f"    {{ const bool cnd = {cond}; {ds} if (cnd) {goto(t)} }}")
            elif op == 2:
                t = (((a + base) & 0xf0000000) | ((w & 0x3ffffff) << 2)) - base
                lines.append(f"    {{ {ds} {goto(t)} }}")
            elif op == 3:
                t = (((a + base) & 0xf0000000) | ((w & 0x3ffffff) << 2)) - base
                lines.append(f"    {{ {ds} {call_to(t, a + 8)} }}")
            elif fn == 8:
                if rs == 31:
                    lines.append(f"    {{ {ds} return; }}")
                else:
                    cases = " ".join(f"case 0x{t + base:x}u: goto L_{t:x};" for t in tbl)
                    lines.append(f"    {{ const uint32_t tgt = {S}; {ds} switch (tgt) {{ {cases} default: iopBadJump(0x{a + base:x}u, tgt); return; }} }}")
            elif fn == 9:
                lines.append(f"    {{ const uint32_t tgt = {S}; {ds} {setr(rd, f'0x{a + 8 + base:x}u')} dispatch(c, tgt); }}")
            a += 8
        # falling off the end -> continue into the next function
        nxt = fe
        if nxt in names:
            lines.append(f"    {fname(nxt)}(c); return;")
        else:
            lines.append(f"    iopBadJump(0x{fe + base - 4:x}u, 0x{fe + base:x}u);")
        return lines

    for a in starts:
        body = translate(a, fext[a])
        o.append(f"static void {fname(a)}(IopCpu &c)")
        o.append("{")
        o.extend(body)
        o.append("}")
        o.append("")
    # dispatcher
    o.append("static void dispatch(IopCpu &c, uint32_t addr)")
    o.append("{")
    o.append("    switch (addr)")
    o.append("    {")
    for a in starts:
        o.append(f"    case 0x{a + base:x}u: {fname(a)}(c); return;")
    for a, lib, idx in stubs:
        o.append(f"    case 0x{a + base:x}u: {hle_name(a)}(c); return;")
    o.append("    default: iopBadJump(c.r[31], addr); return;")
    o.append("    }")
    o.append("}")
    o.append("")
    # import list for documentation / sanity
    o.append("// Imports used: " + ", ".join(sorted(set(hle_name(a) for a, _, _ in stubs))))
    o.append(f"}} // namespace {prefix}")
    open(out, 'w', newline='\n').write("\n".join(o) + "\n")
    print(f"irx_recomp: {len(starts)} functions, {len(stubs)} imports, {len(jt)} jump-table entries, "
          f"image 0x{irx.size:x} bytes at 0x{base:x} -> {out}")


if __name__ == '__main__':
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    gen(sys.argv[1], int(sys.argv[2], 16), sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else 'nusound2')
