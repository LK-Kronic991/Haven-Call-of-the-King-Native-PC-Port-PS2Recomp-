#!/usr/bin/env python3
# terrain_gen.py - writes tools/haven_vu1_terrain_gen.inl (run from anywhere: python tools/vucap/terrain_gen.py)
# Needs vu1_capture_1.bin in the project folder (it holds the program image 30585b5cd5514e36).
#
# Generates straight-line C++ for ranges of the Haven terrain VU1 program (000002ff082972f9).
# Semantics follow the reference VU1 interpreter value path (operands normalized, op under the
# round-toward-zero mode, result normalized, dest lanes only); a pair reads before it writes,
# upper write wins over a lower write to the same register.
import struct, sys, os
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, HERE)
import vudis
def from_elf(path):
    # haven-local: the same program straight from the unpacked game (game.elf), a chain of VIF MPG blocks. Used by the
    # installer (launcher/haven_setup.py), which has no F9 recordings.
    d = open(path, 'rb').read(); o = 0x4a9df8; code = b''
    while d[o + 7] & 0x7f == 0x4a:   # MPG: load address / 8, number of 8-byte instructions (0 = 256)
        addr, num = struct.unpack_from('<HB', d, o + 4)
        if addr * 8 != len(code): break
        code += d[o + 8:o + 8 + (num or 256) * 8]; o += 8 + (num or 256) * 8
    return code
CODE = from_elf(os.environ['HAVEN_GAME_ELF']) if os.environ.get('HAVEN_GAME_ELF') else \
    vudis.load(os.path.join(ROOT, 'vu1_capture_1.bin'), 0x30585b5cd5514e36)
if CODE is None:
    # haven-local: a newer F9 capture may not contain the terrain program; keep the existing generated file.
    _out = os.path.join(ROOT, 'tools', 'haven_vu1_terrain_gen.inl')
    if os.path.exists(_out):
        print('terrain_gen: program 30585b5cd5514e36 not in vu1_capture_1.bin - keeping existing tools/haven_vu1_terrain_gen.inl')
        sys.exit(0)
    sys.exit('terrain_gen: program 30585b5cd5514e36 not in vu1_capture_1.bin and no generated file to fall back on')

# Q reader pc -> DIV pc (from the reference-interpreter trace, identical on every run)
QSRC = {0x1200:0x11d0,0x1208:0x11d0,0x1230:0x11d0,0x1248:0x1208,0x1250:0x1208,0x1258:0x1208,
        0x1278:0x1240,0x1280:0x1240,0x1288:0x1240,0x12e0:0x1288,0x12e8:0x1288,0x12f0:0x1288,
        0x1308:0x12c0,0x1310:0x12c0,0x1318:0x12c0,0x1330:0x12f8,0x1388:0x12f8,0x1390:0x12f8,
        0x13b0:0x1378,0x13f8:0x1378,0x1400:0x1378,0x1420:0x1408,0x1430:0x1408,0x1438:0x1408,
        0x14c0:0x1488,0x14c8:0x1488,0x14d0:0x1488}
PSRC = {0x0f10:0x0e90, 0x0f48:0x0ee8} # MFP pc -> ESUM pc (ESUM latency = 12 cycles)
FLAGOPS = {0x0508, 0x0510, 0x0590}   # FMAC ops whose flags are read (FSAND 0x0530, FMAND 0x05b0)
XYZW = 'xyzw'
def dmask(w): return (w >> 21) & 15
def s11(v): return v - 0x800 if v & 0x400 else v

class Pair:
    pass

def upper(w, pc):
    """returns (code computing temp, list of commits)"""
    d = dmask(w); ft = (w >> 16) & 31; fs = (w >> 11) & 31; fd = (w >> 6) & 31; op = w & 63
    A = lambda r: 'R.vf[%d]' % r
    flags = pc in FLAGOPS
    def bc(r, l): return 'tSplat(%s,%d)' % (A(r), l)
    def fm(kind, dst, a, b, c='R.acc', isacc=False):
        tgt = 'R.acc' if isacc else A(dst)
        if dst == 0 and not isacc: return ('', [])
        if flags:
            code = '    __m128 uT = tFmacF<%s>(%d, %s, %s, %s, R.fl%04x);\n' % (kind, d, a, b, c, pc)
        else:
            code = '    __m128 uT = tFmac<%s>(%s, %s, %s);\n' % (kind, a, b, c)
        return (code, ['    %s = tSel(%s, uT, %d);\n' % (tgt, tgt, d)], ('acc' if isacc else dst))
    if op < 0x3C:
        if op < 0x1C:
            g, l = op >> 2, op & 3
            kinds = {0:'kHavenOpAdd',1:'kHavenOpSub',2:'kHavenOpMadd',3:'kHavenOpMsub',6:'kHavenOpMul'}
            if g in kinds: return fm(kinds[g], fd, A(fs), bc(ft, l))
            if g == 4: return ('    __m128 uT = tMinMax<true>(%s, %s);\n' % (A(fs), bc(ft,l)), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
            if g == 5: return ('    __m128 uT = tMinMax<false>(%s, %s);\n' % (A(fs), bc(ft,l)), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
        Q = None
        if op in (0x1C, 0x20, 0x21, 0x24, 0x25):
            Q = '_mm_set1_ps(R.q%04x)' % QSRC[pc]
        I = '_mm_set1_ps(R.I)'
        tab = {0x1C:('kHavenOpMul',Q),0x1E:('kHavenOpMul',I),0x20:('kHavenOpAdd',Q),0x21:('kHavenOpMadd',Q),0x22:('kHavenOpAdd',I),0x23:('kHavenOpMadd',I),
               0x24:('kHavenOpSub',Q),0x25:('kHavenOpMsub',Q),0x26:('kHavenOpSub',I),0x27:('kHavenOpMsub',I),
               0x28:('kHavenOpAdd',A(ft)),0x29:('kHavenOpMadd',A(ft)),0x2A:('kHavenOpMul',A(ft)),0x2C:('kHavenOpSub',A(ft)),0x2D:('kHavenOpMsub',A(ft))}
        if op in tab: k, b = tab[op]; return fm(k, fd, A(fs), b)
        if op == 0x1D: return ('    __m128 uT = tMinMax<true>(%s, _mm_set1_ps(R.I));\n' % A(fs), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
        if op == 0x1F: return ('    __m128 uT = tMinMax<false>(%s, _mm_set1_ps(R.I));\n' % A(fs), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
        if op == 0x2B: return ('    __m128 uT = tMinMax<true>(%s, %s);\n' % (A(fs), A(ft)), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
        if op == 0x2F: return ('    __m128 uT = tMinMax<false>(%s, %s);\n' % (A(fs), A(ft)), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (fd, fd, d)], fd)
        raise Exception('upper op %x at %x' % (op, pc))
    op2 = (((w >> 6) & 31) << 2) | (w & 3)
    if op2 == 0x2F or d == 0 and op2 not in (0x1F,): return ('', [], None)   # NOP / no dest lanes
    if op2 < 0x10 or 0x18 <= op2 < 0x1C:
        g, l = op2 >> 2, op2 & 3
        kinds = {0:'kHavenOpAdd',1:'kHavenOpSub',2:'kHavenOpMadd',3:'kHavenOpMsub',6:'kHavenOpMul'}
        return fm(kinds[g], 0, A(fs), bc(ft, l), isacc=True)
    if 0x10 <= op2 < 0x14:
        sc = [1.0, 16.0, 4096.0, 32768.0][op2 & 3]
        return ('    __m128 uT = tItof(%s, %.1ff);\n' % (A(fs), sc), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (ft, ft, d)], ft)
    if 0x14 <= op2 < 0x18:
        sc = [1.0, 16.0, 4096.0, 32768.0][op2 & 3]
        return ('    __m128 uT = tFtoi(%s, %.1ff);\n' % (A(fs), sc), ['    R.vf[%d] = tSel(R.vf[%d], uT, %d);\n' % (ft, ft, d)], ft)
    I = '_mm_set1_ps(R.I)'
    tab = {0x1E:('kHavenOpMul',I),0x22:('kHavenOpAdd',I),0x23:('kHavenOpMadd',I),0x26:('kHavenOpSub',I),0x27:('kHavenOpMsub',I),
           0x28:('kHavenOpAdd',A(ft)),0x29:('kHavenOpMadd',A(ft)),0x2A:('kHavenOpMul',A(ft)),0x2C:('kHavenOpSub',A(ft)),0x2D:('kHavenOpMsub',A(ft))}
    if op2 in (0x1C, 0x20, 0x21, 0x24, 0x25):
        Q = '_mm_set1_ps(R.q%04x)' % QSRC[pc]
        k = {0x1C:'kHavenOpMul',0x20:'kHavenOpAdd',0x21:'kHavenOpMadd',0x24:'kHavenOpSub',0x25:'kHavenOpMsub'}[op2]
        return fm(k, 0, A(fs), Q, isacc=True)
    if op2 in tab: k, b = tab[op2]; return fm(k, 0, A(fs), b, isacc=True)
    raise Exception('upper special %x at %x' % (op2, pc))

def lower(w, pc, ibit):
    """returns (code (reads + immediate side effects into temps), commits, ctl) ; ctl = control info"""
    if ibit:
        f = struct.unpack('<f', struct.pack('<I', w))[0]
        return ('', ['    R.I = tNs(tBits(0x%08xu));\n' % w], None, None)
    if w in (0, 0x8000033C): return ('', [], None, None)
    opHi = (w >> 25) & 0x7F
    vt = (w >> 16) & 31; vs = (w >> 11) & 31; vd = (w >> 6) & 31; d = dmask(w); imm = s11(w & 0x7FF)
    adr = lambda base, im: 'tQ(R, R.vi[%d] + (%d))' % (base, im)
    if opHi == 0x00:   # LQ vf[vt], imm(vi[vs])
        if vt == 0: return ('', [], None, None)
        return ('    __m128 lT = tLd(R, %s);\n' % adr(vs, imm), ['    R.vf[%d] = tSel(R.vf[%d], lT, %d);\n' % (vt, vt, d)], ('vf', vt), None)
    if opHi == 0x01:   # SQ vf[vs], imm(vi[vt])
        return ('    tSt(R, %s, R.vf[%d], %d);\n' % (adr(vt, imm), vs, d), [], None, None)
    if opHi == 0x04:   # ILW
        comp = 0 if d & 8 else 1 if d & 4 else 2 if d & 2 else 3
        if vt == 0: return ('', [], None, None)
        return ('    int32_t lI = tLdw(R, %s, %d);\n' % (adr(vs, imm), comp), ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), None)
    if opHi in (0x08, 0x09):
        im = (w & 0x7FF) | ((w >> 10) & 0x7800)
        if im & 0x4000: im -= 0x8000   # int16 of 15-bit? keep as emulator: (int16_t)(...)
        im = struct.unpack('<h', struct.pack('<H', ((w & 0x7FF) | ((w >> 10) & 0x7800)) & 0xFFFF))[0]
        if vt == 0: return ('', [], None, None)
        return ('    int32_t lI = (int16_t)(R.vi[%d] %s (int16_t)(%d));\n' % (vs, '+' if opHi == 8 else '-', im), ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), ('ialu', vt))
    if opHi == 0x15:   # FSSET
        imm12 = (((w >> 21) & 1) << 11) | (w & 0x7FF)
        assert imm12 == 0 and pc == 0x0500
        return ('    R.ss = 0u;\n', [], None, None)
    if opHi == 0x16:   # FSAND
        imm12 = (((w >> 21) & 1) << 11) | (w & 0x7FF)
        assert pc == 0x0530 and imm12 == 0x80
        return ('    int32_t lI = tFsand0530(R);\n', ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), None)
    if opHi == 0x1A:   # FMAND
        assert pc == 0x05b0
        return ('    int32_t lI = (int32_t)(R.mac0590 & (uint32_t)(uint16_t)R.vi[%d]);\n' % vs, ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), None)
    if opHi == 0x20: return ('', [], None, ('b', pc + 8 + imm * 8))
    if opHi == 0x21: return ('', ['    R.vi[%d] = %d;\n' % (vt, (pc + 16) // 8)], ('vi', vt), ('bal', pc + 8 + imm * 8))
    if opHi == 0x24: return ('    R.jr = (uint32_t)(uint16_t)R.vi[%d] * 8u;\n' % vs, [], None, ('jr', None))
    if opHi in (0x28, 0x29):
        return ('    R.br = (int16_t)R.vi[%d] %s (int16_t)R.vi[%d];\n' % (vs, '==' if opHi == 0x28 else '!=', vt), [], None, ('cb', pc + 8 + imm * 8, (vs, vt)))
    if opHi in (0x2C, 0x2D, 0x2E, 0x2F):
        cmp = {0x2C:'< 0',0x2D:'> 0',0x2E:'<= 0',0x2F:'>= 0'}[opHi]
        return ('    R.br = (int16_t)R.vi[%d] %s;\n' % (vs, cmp), [], None, ('cb', pc + 8 + imm * 8, (vs,)))
    if opHi == 0x40:
        funct = w & 0x3F
        if funct in (0x30, 0x31, 0x34, 0x35):
            if vd == 0: return ('', [], None, None)
            e = {0x30:'(int16_t)(R.vi[%d] + R.vi[%d])',0x31:'(int16_t)(R.vi[%d] - R.vi[%d])',0x34:'(R.vi[%d] & R.vi[%d])',0x35:'(R.vi[%d] | R.vi[%d])'}[funct] % (vs, vt)
            return ('    int32_t lI = %s;\n' % e, ['    R.vi[%d] = lI;\n' % vd], ('vi', vd), ('ialu', vd))
        if funct == 0x32:
            imm5 = ((w >> 6) & 31); imm5 = imm5 - 32 if imm5 & 16 else imm5
            if vt == 0: return ('', [], None, None)
            return ('    int32_t lI = (int16_t)(R.vi[%d] + (%d));\n' % (vs, imm5), ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), ('ialu', vt))
        if funct >= 0x3C:
            f2 = (w & 3) | ((w >> 4) & 0x7C)
            if f2 == 0x30:   # MOVE vf[vt] <- vf[vs]
                if vt == 0 or d == 0: return ('', [], None, None)
                return ('    __m128 lT = R.vf[%d];\n' % vs, ['    R.vf[%d] = tSel(R.vf[%d], lT, %d);\n' % (vt, vt, d)], ('vf', vt), None)
            if f2 == 0x31:   # MR32
                if vt == 0 or d == 0: return ('', [], None, None)
                return ('    __m128 lT = _mm_shuffle_ps(R.vf[%d], R.vf[%d], _MM_SHUFFLE(0, 3, 2, 1));\n' % (vs, vs), ['    R.vf[%d] = tSel(R.vf[%d], lT, %d);\n' % (vt, vt, d)], ('vf', vt), None)
            if f2 == 0x38:   # DIV Q, vf[vs][fsf], vf[vt][ftf]
                fsf = (w >> 21) & 3; ftf = (w >> 23) & 3
                return ('    R.q%04x = tDiv(tLane(R.vf[%d], %d), tLane(R.vf[%d], %d)); R.qLast = R.q%04x;\n' % (pc, vs, fsf, vt, ftf, pc), [], None, None)
            if f2 == 0x3B: return ('', [], None, None)   # WAITQ (Q readers are mapped to their DIV)
            if f2 == 0x3C:   # MTIR
                comp = (w >> 21) & 3
                if vt == 0: return ('', [], None, None)
                return ('    int32_t lI = (int32_t)(int16_t)(tBitsOf(R.vf[%d], %d) & 0xFFFFu);\n' % (vs, comp), ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), ('ialu', vt))
            if f2 == 0x3E:   # ILWR
                comp = 0 if d & 8 else 1 if d & 4 else 2 if d & 2 else 3
                if vt == 0: return ('', [], None, None)
                return ('    int32_t lI = tLdw(R, tQr(R, R.vi[%d]), %d);\n' % (vs, comp), ['    R.vi[%d] = lI;\n' % vt], ('vi', vt), None)
            if f2 == 0x3F:   # ISWR
                return ('    tStw(R, tQr(R, R.vi[%d]), R.vi[%d], %d);\n' % (vs, vt, d), [], None, None)
            if f2 == 0x64:   # MFP vf[vt], P
                if vt == 0 or d == 0: return ('', [], None, None)
                return ('    __m128 lT = _mm_set1_ps(R.p%04x);\n' % PSRC[pc], ['    R.vf[%d] = tSel(R.vf[%d], lT, %d);\n' % (vt, vt, d)], ('vf', vt), None)
            if f2 == 0x6C:   # XGKICK
                return ('    tXgkick(R, R.vi[%d]);\n' % vs, [], None, None)
            if f2 == 0x76:   # ESUM P, vf[vs]
                return ('    R.p%04x = tEsum(R.vf[%d]); R.pLast = R.p%04x;\n' % (pc, vs, pc), [], None, None)
            raise Exception('lower special f2 %x at %x' % (f2, pc))
    raise Exception('lower op %x (w %08x) at %x' % (opHi, w, pc))

def gen(start, end, name):
    """pairs start..end inclusive"""
    out = ['static inline void %s(HavenTerrRun &R)\n{\n' % name]
    ctl = None
    prevIalu = None
    for pc in range(start, end + 8, 8):
        lo, up = struct.unpack_from('<II', CODE, pc)
        ibit = (up >> 31) & 1
        ebit = (up >> 30) & 1
        uc = upper(up, pc)
        if len(uc) == 2: uc = (uc[0], uc[1], None)
        lc, lcommit, lw, lctl = lower(lo, pc, ibit)
        if lctl and lctl[0] == 'cb' and prevIalu is not None and prevIalu in lctl[2]:
            raise Exception('branch at %x reads vi%d written by previous IALU op' % (pc, prevIalu))
        prevIalu = lctl[1] if (lctl and lctl[0] == 'ialu') else None
        out.append('    { // %04x\n' % pc)
        out.append(uc[0]); out.append(lc)
        for c in uc[1]: out.append(c)
        if pc == 0x0500: pass
        for c in lcommit:
            if lw and lw[0] == 'vf' and uc[2] == lw[1]: continue   # upper write wins
            out.append(c)
        if pc in FLAGOPS and pc != 0x0590: out.append('    tSsAccum(R, R.fl%04x);\n' % pc)
        if pc == 0x0590: out.append('    R.mac0590 = R.fl0590 & 0xFFFFu;\n')
        if ebit: out.append('    // E bit: the program ends after the next pair\n')
        out.append('    }\n')
        if lctl and lctl[0] in ('b', 'bal', 'jr', 'cb'): ctl = lctl
    out.append('}\n')
    return ''.join(out), ctl


# (start, end_inclusive, expected control: None | ('b',t) | ('bal',t) | ('jr',) | ('cb',t))
B = [
 (0x00f0,0x0140,('cb',0x0150)), (0x0148,0x0148,None), (0x0150,0x0328,('bal',0x0438)),
 (0x0330,0x0360,('cb',0x0430)), (0x0368,0x0428,None), (0x0430,0x0438,None),
 (0x0438,0x0548,('cb',0x0560)), (0x0550,0x0558,('jr',)), (0x0560,0x0578,('cb',0x0588)), (0x0580,0x0588,('jr',)),
 (0x0588,0x05c8,('cb',0x0a98)), (0x05d0,0x05d8,('cb',0x05e8)), (0x05e0,0x05e0,None), (0x05e8,0x0710,('cb',0x0720)),
 (0x0718,0x0720,('cb',0x18a8)),
 (0x0720,0x0720,None), (0x0728,0x0988,('bal',0x0438)), (0x0990,0x09d0,('bal',0x0438)),
 (0x09d8,0x0a18,('bal',0x0438)), (0x0a20,0x0a60,('bal',0x0438)), (0x0a68,0x0a90,('jr',)),
 (0x0a98,0x0ab0,('cb',0x2138)), (0x2138,0x22f8,('b',0x0ab8)), (0x0ab8,0x0ac0,('b',0x0d08)), (0x0d08,0x0dc0,('cb',0x0e10)),
 (0x0dc8,0x0dd8,('cb',0x0c48)), (0x0de0,0x0de8,('cb',0x0b88)), (0x0df0,0x0e08,('cb',0x0ac8)),
 (0x0e10,0x1000,None),
 (0x0ac8,0x0b80,('b',0x1008)), (0x0b88,0x0c40,('b',0x1008)), (0x0c48,0x0d00,('b',0x1008)),
 (0x1008,0x1050,('cb',0x1078)), (0x1058,0x1070,('cb',0x1108)), (0x1078,0x1100,None), (0x1108,0x1520,('jr',)),
 (0x1528,0x1568,('b',0x1868)), (0x1570,0x15b0,('b',0x1868)), (0x15b8,0x15f8,('b',0x1868)), (0x1600,0x1640,('b',0x1868)),
 (0x1648,0x16c8,('b',0x1868)), (0x16d0,0x1750,('b',0x1868)), (0x1758,0x17d8,('b',0x1868)), (0x17e0,0x1860,('b',0x1868)),
 (0x1868,0x1888,('cb',0x1898)), (0x1890,0x1890,None), (0x1898,0x18a0,('jr',)),
 (0x18a8,0x1a28,('bal',0x0438)), (0x1a30,0x1ba8,('bal',0x0438)), (0x1bb0,0x1d28,('bal',0x0438)), (0x1d30,0x1ea8,('bal',0x0438)),
 (0x1eb0,0x1ef0,('jr',)),
]
out = ['// Generated by tools/vucap/terrain_gen.py - do not edit (straight-line blocks of VU1 program 000002ff082972f9)\n']
for a, b, exp in B:
    code, ctl = gen(a, b, 'havenTerr_%04x' % a)
    got = None if ctl is None else ((ctl[0],) if ctl[0] == 'jr' else (ctl[0], ctl[1]))
    if got != exp:
        raise SystemExit('block %04x..%04x: control %s, expected %s' % (a, b, got, exp))
    out.append('// %04x..%04x -> %s\n' % (a, b, exp))
    out.append(code)
# jump table at 0x0030..0x00b8: NOP | B target ; MOVE vf0, vf0
import struct
tab = []
for t in range(0x30, 0xc0, 0x10):
    lo, up = struct.unpack_from('<II', CODE, t)
    lo2, up2 = struct.unpack_from('<II', CODE, t + 8)
    assert (lo >> 25) == 0x20 and up == 0x2ff and up2 == 0x2ff and lo2 == 0x8000033c, hex(t)
    imm = lo & 0x7ff; imm = imm - 0x800 if imm & 0x400 else imm
    tab.append(t + 8 + imm * 8)
out.append('static constexpr uint16_t kHavenTerrJumpTable[9] = {%s}; // targets of the B at 0x0030, 0x0040, ... 0x00b0\n' % ', '.join('0x%04x' % x for x in tab))
dst = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'tools', 'haven_vu1_terrain_gen.inl')
open(dst, 'w', newline='\n').write(''.join(out))
print('ok', len(B), 'blocks; table', [hex(x) for x in tab])
