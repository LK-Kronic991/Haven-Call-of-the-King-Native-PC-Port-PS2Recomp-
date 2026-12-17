#!/usr/bin/env python3
"""RNC ProPack (method 1/2) decompressor + Haven SLUS loader unpacker.

Usage:
  unrnc.py haven <SLUS_205.17> <outdir>   # unpack game ELF + imagel/imager blobs
  unrnc.py file  <in.rnc> <out.bin>       # unpack a raw RNC blob
"""
import struct, sys, os


def _crc_table():
    t = []
    for i in range(256):
        v = i
        for _ in range(8):
            v = (v >> 1) ^ 0xA001 if v & 1 else v >> 1
        t.append(v)
    return t

_CRC = _crc_table()

def rnc_crc(data):
    c = 0
    for b in data:
        c = _CRC[(c ^ b) & 0xFF] ^ (c >> 8)
    return c


class RNCError(Exception):
    pass


def unpack_m2(src, pos, out_size):
    out = bytearray()
    bitbuf = 0
    bitcnt = 0

    def byte():
        nonlocal pos
        if pos >= len(src):
            raise RNCError("ran past end of input")
        b = src[pos]; pos += 1
        return b

    def bits(n):
        nonlocal bitbuf, bitcnt
        v = 0
        for _ in range(n):
            if bitcnt == 0:
                bitbuf = byte(); bitcnt = 8
            v = (v << 1) | ((bitbuf >> 7) & 1)
            bitbuf = (bitbuf << 1) & 0xFF
            bitcnt -= 1
        return v

    def match_offset():
        off = 0
        if bits(1):
            off = bits(1)
            if bits(1):
                off = ((off << 1) | bits(1)) | 4
                if not bits(1):
                    off = (off << 1) | bits(1)
            elif off == 0:
                off = bits(1) + 2
        return ((off << 8) | byte()) + 1

    def copy(count, off):
        if off > len(out):
            raise RNCError(f"bad match offset {off} at out={len(out)}")
        for _ in range(count):
            out.append(out[-off])

    bits(2)  # lock + key flags
    while len(out) < out_size:
        if not bits(1):
            out.append(byte())
            continue
        if bits(1):
            if bits(1):
                if bits(1):
                    cnt = byte() + 8
                    if cnt == 8:          # end-of-chunk marker
                        bits(1)
                        continue
                else:
                    cnt = 3
                copy(cnt, match_offset())
            else:
                copy(2, byte() + 1)
        else:
            cnt = bits(1) + 4
            if bits(1):
                cnt = ((cnt - 1) << 1) + bits(1)
            if cnt != 9:
                copy(cnt, match_offset())
            else:
                n = (bits(4) << 2) + 12
                for _ in range(n):
                    out.append(byte())
    return bytes(out[:out_size])


def rnc_unpack(buf, off=0):
    if buf[off:off + 3] != b"RNC":
        raise RNCError("no RNC signature")
    method = buf[off + 3]
    usize, psize, ucrc, pcrc, leeway, chunks = struct.unpack(">IIHHBB", buf[off + 4:off + 18])
    packed = buf[off + 18:off + 18 + psize]
    if rnc_crc(packed) != pcrc:
        raise RNCError(f"packed CRC mismatch (method {method})")
    if method != 2:
        raise RNCError(f"method {method} not implemented")
    data = unpack_m2(buf, off + 18, usize)
    ok = rnc_crc(data) == ucrc
    return data, {"method": method, "unpacked": usize, "packed": psize,
                  "crc_ok": ok, "chunks": chunks}


def haven(slus, outdir):
    d = open(slus, "rb").read()
    # ELF vaddr -> file offset (single LOAD segment: vaddr 0x1000000 @ off 0x1000)
    v2o = lambda va: va - 0x1000000 + 0x1000
    os.makedirs(outdir, exist_ok=True)
    targets = [("game.elf", 0x1001A00, 0x000FF000),
               ("imagel.bin", 0x123B208, 0x01EB0000),
               ("imager.bin", 0x1245C2C, 0x01FB0000)]
    for name, va, dest in targets:
        o = v2o(va)
        if d[o:o + 3] != b"RNC":
            print(f"{name}: not RNC-packed at 0x{va:08x} (sig {d[o:o+4]!r})")
            continue
        data, info = rnc_unpack(d, o)
        open(os.path.join(outdir, name), "wb").write(data)
        print(f"{name}: {info}  loads at 0x{dest:08x}  first bytes {data[:8].hex()}")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    mode, a, b = sys.argv[1:]
    if mode == "haven":
        haven(a, b)
    else:
        data, info = rnc_unpack(open(a, "rb").read())
        open(b, "wb").write(data)
        print(info)
