"""Makes launcher.ico from icon.png (the launcher picture; see-through corners are kept, a plain white background
becomes see-through). Plain Python, no extra packages.   python make_icon.py"""
import math, os, struct, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = [16, 24, 32, 48, 64, 128, 256]


def read_png(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n'
    i, idat = 8, b''
    while i < len(d):
        n, t = struct.unpack('>I4s', d[i:i + 8])
        c = d[i + 8:i + 8 + n]
        if t == b'IHDR':
            w, h, depth, ctype = struct.unpack('>IIBB', c[:10])
        elif t == b'IDAT':
            idat += c
        i += 12 + n
    assert depth == 8 and ctype in (2, 6), (depth, ctype)
    bpp = 4 if ctype == 6 else 3
    raw, stride, out, prev = zlib.decompress(idat), w * bpp, [], bytearray(w * bpp)
    for y in range(h):
        f, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out.append(line)
        prev = line
    return w, h, bpp, out


def png(n, px):
    raw = b''.join(b'\0' + bytes(px[y * n * 4:(y + 1) * n * 4]) for y in range(n))
    ch = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    return b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 9)) + ch(b'IEND', b'')


def main():
    w, h, bpp, rows = read_png(os.path.join(HERE, 'icon.png'))
    alpha = (lambda x, y: rows[y][x * 4 + 3]) if bpp == 4 else (lambda x, y: 0 if sum(rows[y][x * 3:x * 3 + 3]) > 690 else 255)
    # crop to the picture itself (what is not see-through / white)
    left = min(x for x in range(w) if alpha(x, h // 2))
    right = max(x for x in range(w) if alpha(x, h // 2)) + 1
    top = min(y for y in range(h) if alpha(w // 2, y))
    bottom = max(y for y in range(h) if alpha(w // 2, y)) + 1
    print('picture', left, top, right, bottom)
    W, H = right - left, bottom - top
    images = []
    for n in SIZES:
        out = bytearray(n * n * 4)
        for oy in range(n):
            y0, y1 = top + oy * H // n, top + max((oy + 1) * H // n, oy * H // n + 1)
            for ox in range(n):
                x0, x1 = left + ox * W // n, left + max((ox + 1) * W // n, ox * W // n + 1)
                step = max(1, (x1 - x0) // 8)   # at most 8x8 samples per icon pixel
                r = g = b = a = cnt = 0
                for y in range(y0, y1, step):
                    row = rows[y]
                    for x in range(x0, x1, step):
                        k = alpha(x, y)
                        i = x * bpp
                        r += row[i] * k; g += row[i + 1] * k; b += row[i + 2] * k; a += k; cnt += 1
                o = (oy * n + ox) * 4
                out[o:o + 4] = bytes((r // a, g // a, b // a, a // cnt) if a else (0, 0, 0, 0))
        images.append(png(n, out))
    head, at = struct.pack('<HHH', 0, 1, len(SIZES)), 6 + 16 * len(SIZES)
    for n, d in zip(SIZES, images):
        head += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(d), at)
        at += len(d)
    open(os.path.join(HERE, 'launcher.ico'), 'wb').write(head + b''.join(images))
    open(os.path.join(HERE, '..', '..', 'work', 'icon', 'preview_256.png'), 'wb').write(images[-1]) if os.path.isdir(os.path.join(HERE, '..', '..', 'work', 'icon')) else None
    print('launcher.ico:', ', '.join(map(str, SIZES)))


main()
