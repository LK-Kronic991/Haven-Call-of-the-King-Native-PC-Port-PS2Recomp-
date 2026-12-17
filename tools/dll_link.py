#!/usr/bin/env python3
"""Haven DLL linker: give every DLL.DAT level module a fixed home and fold it into the ELF.

Haven loads its level code at run time from DLL.DAT (SN Systems "SNR1" relocatable
modules) into whatever heap address is free.  A static recompiler can't follow code
that moves, so this tool:

  1. gives each of the 35 modules its own fixed address above the normal 32MB
     (DLL_BASE, the runtime is patched to 64MB of guest RAM),
  2. relocates each module there exactly the way Haven's relocate_dll() would,
     resolving imports against the main program's export table,
  3. writes work/unpacked/haven_full.elf = game.elf + one extra segment holding all
     relocated modules + function symbols, so ps2_recomp translates them too,
  4. writes tools/PS2Recomp/.../haven_dll_table.h for the runtime hook, which copies
     each module to its fixed address when the game loads it.

usage: dll_link.py <game.elf> <DLL.DAT> <out.elf> <out_table.h>
"""
import re
import struct
import sys

DLL_BASE = 0x02000000
ALIGN = 0x1000
MAIN_DLL_ROOT = 0x5BD080      # sn_dll_header_root (main program's SNR1 export header)

R_HALF, R_WORD, R_JMP26, R_HI16, R_LO16 = 1, 2, 4, 5, 6


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def is_break(ins):
    return (ins & 0xFC00003F) == 0x0D


def apply_reloc(img, off, rtype, value):
    """Mirror of the game's relocation routine at 0x328258."""
    value &= 0xFFFFFFFF
    if rtype == R_WORD:
        struct.pack_into('<I', img, off, value)
    elif rtype == R_HALF:
        struct.pack_into('<H', img, off, value & 0xFFFF)
    elif rtype == R_JMP26:
        ins = u32(img, off)
        if not is_break(ins):
            struct.pack_into('<I', img, off, (ins & 0xFC000000) | ((value >> 2) & 0x03FFFFFF))
    elif rtype == R_HI16:
        if not is_break(u32(img, off)):
            struct.pack_into('<H', img, off, ((value + 0x8000) >> 16) & 0xFFFF)
    elif rtype == R_LO16:
        if not is_break(u32(img, off)):
            struct.pack_into('<H', img, off, value & 0xFFFF)
    elif rtype == 0:
        pass
    else:
        raise ValueError(f'unsupported relocation type {rtype}')


class Elf:
    def __init__(self, path):
        self.d = bytearray(open(path, 'rb').read())
        d = self.d
        assert d[:4] == b'\x7fELF'
        self.phoff = u32(d, 0x1C)
        self.shoff = u32(d, 0x20)
        self.phentsize, self.phnum, self.shentsize, self.shnum, self.shstrndx = struct.unpack_from('<HHHHH', d, 0x2A)
        self.ph = [list(struct.unpack_from('<8I', d, self.phoff + i * 32)) for i in range(self.phnum)]
        self.sh = [list(struct.unpack_from('<10I', d, self.shoff + i * 40)) for i in range(self.shnum)]

    def off_of(self, va):
        for p in self.ph:
            if p[0] == 1 and p[2] <= va < p[2] + p[4]:
                return p[1] + va - p[2]
        return None

    def rd(self, va, n):
        o = self.off_of(va)
        return bytes(self.d[o:o + n])

    def cstr(self, va):
        return self.rd(va, 256).split(b'\0')[0].decode('latin1')

    def secname(self, i):
        ss = self.sh[self.shstrndx]
        o = ss[4] + self.sh[i][0]
        return self.d[o:self.d.index(b'\0', o)].decode()


def load_modules(path):
    d = open(path, 'rb').read()
    starts = [i for i in range(0, len(d), 2048) if d[i:i + 4] == b'SNR1'] + [len(d)]
    mods = []
    for a, b in zip(starts, starts[1:]):
        img = bytearray(d[a:b])
        h = list(struct.unpack_from('<12I', img, 0))
        name = img[h[5]:].split(b'\0')[0].decode()
        syms = []
        for i in range(h[4]):
            nm, val, hs, ty, fl = struct.unpack_from('<IIHBB', img, h[3] + i * 12)
            syms.append(dict(name=img[nm:].split(b'\0')[0].decode('latin1'), value=val, hash=hs, type=ty))
        rel = [struct.unpack_from('<III', img, h[1] + i * 12) for i in range(h[2])]
        mods.append(dict(name=name, img=img, hdr=h, syms=syms, rel=rel, file_size=b - a))
    return mods


def text_end(m):
    img, h = m['img'], m['hdr']
    data_sites = [r[0] for r in m['rel'] if (r[1] & 0xFF) == R_WORD]
    ctor = [s['value'] for s in m['syms'] if s['name'] in ('__CTOR_LIST__', '__DTOR_LIST__')]
    limit = min(data_sites + ctor + [h[1]])
    last = None
    for a in range(0x100, limit, 4):
        if u32(img, a) == 0x03E00008:
            last = a
    code_sites = [r[0] for r in m['rel'] if (r[1] & 0xFF) in (R_JMP26, R_HI16, R_LO16)]
    end = last + 8
    assert not code_sites or max(code_sites) < end, m['name']
    return end


def ident(s):
    s = re.sub(r'[^A-Za-z0-9_]', '_', s)
    return s if s and not s[0].isdigit() else '_' + s


def main():
    elf_path, dat_path, out_elf, out_hdr = sys.argv[1:5]
    elf = Elf(elf_path)
    mods = load_modules(dat_path)

    # ---- main program's exports / imports (sn_dll_header_root)
    rh = struct.unpack('<13I', elf.rd(MAIN_DLL_ROOT, 52))
    main_syms = []
    for i in range(rh[4]):
        nm, val, hs, ty, fl = struct.unpack('<IIHBB', elf.rd(rh[3] + i * 12, 12))
        main_syms.append(dict(name=elf.cstr(nm), value=val, hash=hs, type=ty))
    main_exports = {(s['hash'], s['name']): s['value'] for s in main_syms if s['type'] in (2, 3, 4)}

    # ---- assign fixed addresses
    addr = DLL_BASE
    for m in mods:
        m['size'] = max(m['file_size'], m['hdr'][11])
        m['reserve'] = (m['size'] + ALIGN - 1) & ~(ALIGN - 1)
        m['base'] = addr
        m['short'] = ident(m['name'].rsplit('.', 1)[0])
        m['pristine'] = bytes(m['img'])
        m['text_end'] = text_end(m)
        addr += m['reserve']
    region_end = addr

    dll_exports = {}
    for m in mods:
        for s in m['syms']:
            if s['type'] == 2:
                dll_exports.setdefault((s['hash'], s['name']), m['base'] + s['value'])

    # ---- relocate every module at its fixed base (mirror of relocate_dll 0x3289F8)
    problems = []
    for m in mods:
        img, h, base = m['img'], m['hdr'], m['base']
        for idx in (1, 3, 5, 6, 7, 8):
            if h[idx]:
                struct.pack_into('<I', img, idx * 4, h[idx] + base)
        struct.pack_into('<I', img, 0x30, 0)
        values = []
        for i, s in enumerate(m['syms']):
            t = s['type']
            if t in (0, 2, 3):
                v = s['value'] + base
            elif t == 1:
                key = (s['hash'], s['name'])
                v = main_exports.get(key, dll_exports.get(key, 0))
                if v == 0:
                    problems.append(f"{m['name']}: unresolved import {s['name']}")
            else:
                v = s['value']
            values.append(v & 0xFFFFFFFF)
            o = h[3] + i * 12
            struct.pack_into('<II', img, o, u32(img, o) + base, v & 0xFFFFFFFF)
        for i, (off, info, addend) in enumerate(m['rel']):
            apply_reloc(img, off, info & 0xFF, values[info >> 8] + addend)
            struct.pack_into('<I', img, h[1] + i * 12, off + base)
        m['symvals'] = values

    # ---- function starts per module
    for m in mods:
        base, te, img = m['base'], m['text_end'], m['pristine']
        lo, hi = base + 0x100, base + te
        starts = {}
        for s, v in zip(m['syms'], m['symvals']):
            if s['type'] == 2 and lo <= v < hi:
                starts[v] = s['name']
        for idx in (6, 7):
            if m['hdr'][idx]:
                starts.setdefault(base + m['hdr'][idx], 'init' if idx == 6 else 'fini')
        jal_targets = set()
        for off, info, addend in m['rel']:
            t = info & 0xFF
            v = (m['symvals'][info >> 8] + addend) & 0xFFFFFFFF
            if t == R_JMP26 and (u32(img, off) >> 26) == 3 and lo <= v < hi:
                jal_targets.add(v)
            elif t in (R_WORD, R_LO16) and lo <= v < hi and v % 4 == 0:
                # address taken: only trust it if it sits right after a function epilogue
                prev = [u32(img, v - base - k) for k in (8, 12)] if v - base >= 0x10C else []
                if v == lo or 0x03E00008 in prev:
                    jal_targets.add(v)
        for v in jal_targets:
            starts.setdefault(v, 'sub_%x' % v)
        if lo not in starts:
            starts[lo] = 'sub_%x' % lo
        m['funcs'] = sorted(starts.items())

    # ---- main-program call sites that jump straight into DLL code (pre-link them)
    main_patched = 0
    for i in range(rh[2]):
        off, info, addend = struct.unpack('<III', elf.rd(rh[1] + i * 12, 12))
        s = main_syms[info >> 8]
        if (info & 0xFF) != R_JMP26 or s['type'] != 1:
            continue
        v = dll_exports.get((s['hash'], s['name']))
        if v is None:
            problems.append(f"main: import {s['name']} not exported by any DLL")
            continue
        fo = elf.off_of(off)
        apply_reloc(elf.d, fo, R_JMP26, v + addend)
        main_patched += 1

    # ---- build the new ELF
    d = elf.d
    blob = bytearray(region_end - DLL_BASE)
    for m in mods:
        o = m['base'] - DLL_BASE
        blob[o:o + len(m['img'])] = m['img']

    def align(n, a):
        return (n + a - 1) & ~(a - 1)

    out = bytearray(d)
    # program header for the DLL segment (room exists between the phdr table and the first segment)
    first_seg = min(p[1] for p in elf.ph if p[0] == 1)
    assert elf.phoff + (elf.phnum + 1) * 32 <= first_seg
    out.extend(b'\0' * (align(len(out), 0x1000) - len(out)))
    blob_off = len(out)
    out.extend(blob)
    struct.pack_into('<8I', out, elf.phoff + elf.phnum * 32,
                     1, blob_off, DLL_BASE, DLL_BASE, len(blob), len(blob), 7, 0x1000)
    struct.pack_into('<H', out, 0x2C, elf.phnum + 1)

    sh = [list(s) for s in elf.sh]
    shstr = bytearray(d[sh[elf.shstrndx][4]:sh[elf.shstrndx][4] + sh[elf.shstrndx][5]])
    symtab_i = next(i for i, s in enumerate(sh) if s[1] == 2)
    strtab_i = sh[symtab_i][6]
    symtab = bytearray(d[sh[symtab_i][4]:sh[symtab_i][4] + sh[symtab_i][5]])
    strtab = bytearray(d[sh[strtab_i][4]:sh[strtab_i][4] + sh[strtab_i][5]])

    def add_secname(n):
        o = len(shstr)
        shstr.extend(n.encode() + b'\0')
        return o

    def add_str(n):
        o = len(strtab)
        strtab.extend(n.encode() + b'\0')
        return o

    nfuncs = 0
    for m in mods:
        b, te = m['base'], m['text_end']
        text_idx = len(sh)
        sh.append([add_secname(f".dll.{m['short']}.text"), 1, 6, b + 0x100, blob_off + (b - DLL_BASE) + 0x100,
                   te - 0x100, 0, 0, 16, 0])
        sh.append([add_secname(f".dll.{m['short']}.data"), 1, 3, b + te, blob_off + (b - DLL_BASE) + te,
                   m['reserve'] - te, 0, 0, 16, 0])
        sh.append([add_secname(f".dll.{m['short']}.hdr"), 1, 2, b, blob_off + (b - DLL_BASE), 0x100, 0, 0, 16, 0])
        funcs = m['funcs']
        for k, (a, n) in enumerate(funcs):
            end = funcs[k + 1][0] if k + 1 < len(funcs) else b + te
            sym_name = ident(f"{m['short']}_{n}")
            symtab.extend(struct.pack('<IIIBBH', add_str(sym_name), a, end - a, 0x12, 0, text_idx))
            nfuncs += 1

    out.extend(b'\0' * (align(len(out), 16) - len(out)))
    sh[symtab_i][4], sh[symtab_i][5] = len(out), len(symtab)
    out.extend(symtab)
    sh[strtab_i][4], sh[strtab_i][5] = len(out), len(strtab)
    out.extend(strtab)
    sh[elf.shstrndx][4], sh[elf.shstrndx][5] = len(out), len(shstr)
    out.extend(shstr)
    out.extend(b'\0' * (align(len(out), 16) - len(out)))
    new_shoff = len(out)
    for s in sh:
        out.extend(struct.pack('<10I', *s))
    struct.pack_into('<I', out, 0x20, new_shoff)
    struct.pack_into('<H', out, 0x30, len(sh))
    open(out_elf, 'wb').write(out)

    # ---- runtime table
    with open(out_hdr, 'w', newline='\n') as f:
        f.write('// Generated by tools/dll_link.py - fixed homes for Haven DLL.DAT modules.\n#pragma once\n#include <cstdint>\n\n')
        f.write(f'static constexpr uint32_t kHavenDllRegionBase = 0x{DLL_BASE:08X}u;\n')
        f.write(f'static constexpr uint32_t kHavenDllRegionEnd = 0x{region_end:08X}u;\n\n')
        f.write('struct HavenDllModule { const char *name; uint32_t base; uint32_t reserve; uint32_t initOffset; };\n')
        f.write('static const HavenDllModule kHavenDllModules[] = {\n')
        for m in mods:
            f.write(f'    {{"{m["name"]}", 0x{m["base"]:08X}u, 0x{m["reserve"]:X}u, 0x{m["hdr"][6]:X}u}},\n')
        f.write('};\n')

    print(f'dll_link: {len(mods)} modules at 0x{DLL_BASE:08X}-0x{region_end:08X} '
          f'({(region_end - DLL_BASE) // 1024} KB), {nfuncs} function symbols, '
          f'{main_patched} main-program call sites linked')
    for p in problems:
        print('  warning:', p)
    return 0


if __name__ == '__main__':
    sys.exit(main())
