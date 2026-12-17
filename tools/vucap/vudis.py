#!/usr/bin/env python3
# Minimal VU1 microcode disassembler + capture extractor.
#   vudis.py capture.bin <hash-hex> [start] [end]  -> disassembles that program's code
import struct, sys

def dest(w):
    d = (w >> 21) & 15
    return ''.join(c for c, b in zip('xyzw', (8, 4, 2, 1)) if d & b)

BC = 'xyzw'
UP = {0x1C: 'MULq', 0x1D: 'MAXi', 0x1E: 'MULi', 0x1F: 'MINIi', 0x20: 'ADDq', 0x21: 'MADDq', 0x22: 'ADDi', 0x23: 'MADDi',
      0x24: 'SUBq', 0x25: 'MSUBq', 0x26: 'SUBi', 0x27: 'MSUBi', 0x28: 'ADD', 0x29: 'MADD', 0x2A: 'MUL', 0x2B: 'MAX',
      0x2C: 'SUB', 0x2D: 'MSUB', 0x2E: 'OPMSUB', 0x2F: 'MINI'}
UPBC = {0: 'ADD', 1: 'SUB', 2: 'MADD', 3: 'MSUB', 4: 'MAX', 5: 'MINI', 6: 'MUL'}
SP = {0x1C: 'MULAq', 0x1D: 'ABS', 0x1E: 'MULAi', 0x1F: 'CLIP', 0x20: 'ADDAq', 0x21: 'MADDAq', 0x22: 'ADDAi', 0x23: 'MADDAi',
      0x24: 'SUBAq', 0x25: 'MSUBAq', 0x26: 'SUBAi', 0x27: 'MSUBAi', 0x28: 'ADDA', 0x29: 'MADDA', 0x2A: 'MULA', 0x2C: 'SUBA',
      0x2D: 'MSUBA', 0x2E: 'OPMULA', 0x2F: 'NOP'}
SPBC = {0: 'ADDA', 1: 'SUBA', 2: 'MADDA', 3: 'MSUBA', 6: 'MULA'}


def upper(w):
    flags = ''.join(n for n, b in (('I', 31), ('E', 30), ('M', 29), ('D', 28), ('T', 27)) if (w >> b) & 1)
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    op = w & 63
    d = dest(w)
    if op >= 0x3C:
        op2 = (((w >> 6) & 31) << 2) | (w & 3)
        if op2 < 0x10 or 0x18 <= op2 < 0x1C:
            g = op2 >> 2
            return f'{SPBC.get(g, "?")}{BC[op2 & 3]}.{d} ACC, vf{fs}, vf{ft}{BC[op2 & 3]}', flags
        if 0x10 <= op2 < 0x14:
            return f'ITOF{[0, 4, 12, 15][op2 & 3]}.{d} vf{ft}, vf{fs}', flags
        if 0x14 <= op2 < 0x18:
            return f'FTOI{[0, 4, 12, 15][op2 & 3]}.{d} vf{ft}, vf{fs}', flags
        n = SP.get(op2, f'SP?{op2:x}')
        if n == 'NOP':
            return 'NOP', flags
        if n in ('ABS',):
            return f'ABS.{d} vf{ft}, vf{fs}', flags
        if n == 'CLIP':
            return f'CLIPw.xyz vf{fs}, vf{ft}', flags
        return f'{n}.{d} ACC, vf{fs}, vf{ft}', flags
    if op < 0x1C:
        return f'{UPBC.get(op >> 2, "?")}{BC[op & 3]}.{d} vf{fd}, vf{fs}, vf{ft}{BC[op & 3]}', flags
    return f'{UP.get(op, f"U?{op:x}")}.{d} vf{fd}, vf{fs}, vf{ft}', flags


L1 = {0x30: 'IADD', 0x31: 'ISUB', 0x32: 'IADDI', 0x34: 'IAND', 0x35: 'IOR'}
L2 = {0x30: 'MOVE', 0x31: 'MR32', 0x34: 'LQI', 0x35: 'SQI', 0x36: 'LQD', 0x37: 'SQD', 0x38: 'DIV', 0x39: 'SQRT', 0x3A: 'RSQRT',
      0x3B: 'WAITQ', 0x3C: 'MTIR', 0x3D: 'MFIR', 0x3E: 'ILWR', 0x3F: 'ISWR', 0x40: 'RNEXT', 0x41: 'RGET', 0x42: 'RINIT',
      0x43: 'RXOR', 0x64: 'MFP', 0x68: 'XTOP', 0x69: 'XITOP', 0x6C: 'XGKICK', 0x70: 'ESADD', 0x71: 'ERSADD', 0x72: 'ELENG',
      0x73: 'ERLENG', 0x74: 'EATANxy', 0x75: 'EATANxz', 0x76: 'ESUM', 0x78: 'ESQRT', 0x79: 'ERSQRT', 0x7A: 'ERCPR',
      0x7B: 'WAITP', 0x7C: 'ESIN', 0x7D: 'EATAN', 0x7E: 'EEXP'}
LO = {0x00: 'LQ', 0x01: 'SQ', 0x04: 'ILW', 0x05: 'ISW', 0x08: 'IADDIU', 0x09: 'ISUBIU', 0x10: 'FCEQ', 0x11: 'FCSET',
      0x12: 'FCAND', 0x13: 'FCOR', 0x14: 'FSEQ', 0x15: 'FSSET', 0x16: 'FSAND', 0x17: 'FSOR', 0x18: 'FMEQ', 0x1A: 'FMAND',
      0x1B: 'FMOR', 0x1C: 'FCGET', 0x20: 'B', 0x21: 'BAL', 0x24: 'JR', 0x25: 'JALR', 0x28: 'IBEQ', 0x29: 'IBNE',
      0x2C: 'IBLTZ', 0x2D: 'IBGTZ', 0x2E: 'IBLEZ', 0x2F: 'IBGEZ'}


def s11(v):
    v &= 0x7FF
    return v - 0x800 if v & 0x400 else v


def lower(w, pc, upflags):
    if 'I' in upflags:
        return f'LOI {struct.unpack("<f", struct.pack("<I", w))[0]!r}'
    ft, fs, fd = (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    d = dest(w)
    fsf, ftf = (w >> 21) & 3, (w >> 23) & 3
    if (w >> 25) == 0x40:
        op = w & 63
        if op >= 0x3C:
            op2 = (((w >> 6) & 31) << 2) | (w & 3)
            n = L2.get(op2, f'L2?{op2:x}')
            if n in ('MOVE', 'MR32'):
                return f'{n}.{d} vf{ft}, vf{fs}'
            if n in ('LQI', 'LQD'):
                return f'{n}.{d} vf{ft}, (vi{fs}{"++" if n == "LQI" else "--"})'
            if n in ('SQI', 'SQD'):
                return f'{n}.{d} vf{fs}, (vi{ft}{"++" if n == "SQI" else "--"})'
            if n in ('DIV', 'RSQRT'):
                return f'{n} Q, vf{fs}{BC[fsf]}, vf{ft}{BC[ftf]}'
            if n == 'SQRT':
                return f'SQRT Q, vf{ft}{BC[ftf]}'
            if n == 'MTIR':
                return f'MTIR vi{ft}, vf{fs}{BC[fsf]}'
            if n == 'MFIR':
                return f'MFIR.{d} vf{ft}, vi{fs}'
            if n in ('ILWR', 'ISWR'):
                return f'{n}.{d} vi{ft}, (vi{fs})'
            if n in ('XTOP', 'XITOP'):
                return f'{n} vi{ft}'
            if n == 'XGKICK':
                return f'XGKICK vi{fs}'
            if n == 'MFP':
                return f'MFP.{d} vf{ft}, P'
            if n.startswith('E') or n in ('ESADD',):
                return f'{n} P, vf{fs}{"" if n in ("ESADD","ERSADD","ELENG","ERLENG","ESUM","EATANxy","EATANxz") else BC[fsf]}'
            return n
        n = L1.get(op, f'L1?{op:x}')
        if n == 'IADDI':
            return f'IADDI vi{ft}, vi{fs}, {((w >> 6) & 31) - 32 if (w >> 10) & 1 else (w >> 6) & 31}'
        return f'{n} vi{fd}, vi{fs}, vi{ft}'
    op = w >> 25
    n = LO.get(op, f'L?{op:x}')
    imm = s11(w)
    if n == 'LQ':
        return f'LQ.{d} vf{ft}, {imm}(vi{fs})'
    if n == 'SQ':
        return f'SQ.{d} vf{fs}, {imm}(vi{ft})'
    if n in ('ILW', 'ISW'):
        return f'{n}.{d} vi{ft}, {imm}(vi{fs})'
    if n in ('IADDIU', 'ISUBIU'):
        return f'{n} vi{ft}, vi{fs}, {((w >> 10) & 0x7800) | (w & 0x7FF)}'
    if n in ('B', 'BAL', 'IBEQ', 'IBNE', 'IBLTZ', 'IBGTZ', 'IBLEZ', 'IBGEZ'):
        t = (pc + 8 + imm * 8) & 0x3FFF
        if n == 'BAL':
            return f'BAL vi{ft}, 0x{t:04x}'
        if n in ('IBEQ', 'IBNE'):
            return f'{n} vi{ft}, vi{fs}, 0x{t:04x}'
        if n == 'B':
            return f'B 0x{t:04x}'
        return f'{n} vi{fs}, 0x{t:04x}'
    if n in ('JR', 'JALR'):
        return f'{n} vi{ft}, vi{fs}' if n == 'JALR' else f'JR vi{fs}'
    if n.startswith('F'):
        return f'{n} vi{ft}, 0x{w & 0xFFFFFF:x}'
    return n


def load(capture, want):
    with open(capture, 'rb') as f:
        f.read(16)
        while True:
            hd = f.read(16)
            if len(hd) < 16:
                return None
            h = struct.unpack('<4I', hd)
            hsh = struct.unpack('<Q', f.read(8))[0]
            f.seek(664, 1)
            code = f.read(h[1]) if h[3] else None
            f.seek(h[2], 1)
            if code and hsh == want:
                return code


if __name__ == '__main__':
    code = load(sys.argv[1], int(sys.argv[2], 16))
    a = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0
    b = int(sys.argv[4], 0) if len(sys.argv) > 4 else len(code)
    for pc in range(a, min(b, len(code)), 8):
        lo, up = struct.unpack_from('<II', code, pc)
        u, fl = upper(up)
        print(f'{pc:04x}: {u:40s} {fl:3s} | {lower(lo, pc, fl)}')
