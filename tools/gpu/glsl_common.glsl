// ---- haven-local GPU GS renderer: shared GLSL (GS local memory addressing) ----
layout(std430, binding = 0) coherent buffer HVram { uint vram[]; };
#ifdef HAVEN_SNAP_WRITABLE
layout(std430, binding = 5) buffer HSnap { uint snapv[]; };
#else
layout(std430, binding = 5) readonly buffer HSnap { uint snapv[]; };
#endif

// layout classes: 0 L32, 1 LZ32, 2 L16, 3 L16S, 4 LZ16, 5 LZ16S, 6 L8, 7 L4
void psmInfo(uint psm, out uint layoutId, out uint elemBits, out uint bits, out uint shiftBits)
{
    shiftBits = 0u;
    switch (psm)
    {
    case 0x00u: layoutId = 0u; elemBits = 32u; bits = 32u; break;
    case 0x01u: layoutId = 0u; elemBits = 32u; bits = 24u; break;
    case 0x02u: layoutId = 2u; elemBits = 16u; bits = 16u; break;
    case 0x0Au: layoutId = 3u; elemBits = 16u; bits = 16u; break;
    case 0x13u: layoutId = 6u; elemBits = 8u; bits = 8u; break;
    case 0x14u: layoutId = 7u; elemBits = 4u; bits = 4u; break;
    case 0x1Bu: layoutId = 0u; elemBits = 32u; bits = 8u; shiftBits = 24u; break;
    case 0x24u: layoutId = 0u; elemBits = 32u; bits = 4u; shiftBits = 24u; break;
    case 0x2Cu: layoutId = 0u; elemBits = 32u; bits = 4u; shiftBits = 28u; break;
    case 0x30u: layoutId = 1u; elemBits = 32u; bits = 32u; break;
    case 0x31u: layoutId = 1u; elemBits = 32u; bits = 24u; break;
    case 0x32u: layoutId = 4u; elemBits = 16u; bits = 16u; break;
    case 0x3Au: layoutId = 5u; elemBits = 16u; bits = 16u; break;
    default: layoutId = 0u; elemBits = 32u; bits = 32u; break;
    }
}

uint elementIndex(uint layoutId, uint bp, uint bw, uint x, uint y)
{
    uint pw, ph, bwid, bhei, perBlock, blk, pix;
    if (layoutId <= 1u) { pw = 64u; ph = 32u; bwid = 8u; bhei = 8u; perBlock = 64u; }
    else if (layoutId <= 5u) { pw = 64u; ph = 64u; bwid = 16u; bhei = 8u; perBlock = 128u; }
    else if (layoutId == 6u) { pw = 128u; ph = 64u; bwid = 16u; bhei = 16u; perBlock = 256u; }
    else { pw = 128u; ph = 128u; bwid = 32u; bhei = 16u; perBlock = 512u; }
    uint pagesPerRow = (bw * 64u) / pw;
    uint page = (y / ph) * pagesPerRow + (x / pw);
    uint px = x % pw, py = y % ph;
    uint bi = (py / bhei) * (pw / bwid) + px / bwid;
    uint pi = (py % bhei) * bwid + px % bwid;
    blk = swz[layoutId * 32u + bi];
    pix = swz[kHavenPixOff[layoutId] + pi];
    uint block = (bp + page * 32u + blk) & 16383u;
    return block * perBlock + pix;
}

// Bit address of the pixel and its width in bits.
uint pixelBit(uint psm, uint bp, uint bw, uint x, uint y, out uint bits)
{
    uint layoutId, elemBits, shiftBits;
    psmInfo(psm, layoutId, elemBits, bits, shiftBits);
    return elementIndex(layoutId, bp, bw, x, y) * elemBits + shiftBits;
}

uint readPx(uint psm, uint bp, uint bw, uint x, uint y)
{
    uint bits;
    uint bit = pixelBit(psm, bp, bw, x, y, bits);
    uint v = vram[bit >> 5] >> (bit & 31u);
    return bits == 32u ? v : (v & ((1u << bits) - 1u));
}

uint readPxSnap(uint psm, uint bp, uint bw, uint x, uint y)
{
    uint bits;
    uint bit = pixelBit(psm, bp, bw, x, y, bits);
    uint v = snapv[bit >> 5] >> (bit & 31u);
    return bits == 32u ? v : (v & ((1u << bits) - 1u));
}

void writeBits(uint bit, uint bits, uint value)
{
    uint w = bit >> 5;
    if (bits == 32u)
    {
        vram[w] = value;
        return;
    }
    uint sh = bit & 31u;
    uint mask = ((1u << bits) - 1u) << sh;
    atomicAnd(vram[w], ~mask);
    atomicOr(vram[w], (value << sh) & mask);
}

void writePx(uint psm, uint bp, uint bw, uint x, uint y, uint value)
{
    uint bits;
    uint bit = pixelBit(psm, bp, bw, x, y, bits);
    writeBits(bit, bits, value);
}

uint rgba5551to8888(uint c)
{
    return ((c & 0x1Fu) << 3) | (((c >> 5) & 0x1Fu) << 11) | (((c >> 10) & 0x1Fu) << 19) | (((c >> 15) & 1u) << 31);
}

uint rgba8888to5551(uint c)
{
    return ((c & 0xFFu) >> 3) | ((((c >> 8) & 0xFFu) >> 3) << 5) | ((((c >> 16) & 0xFFu) >> 3) << 10) | ((((c >> 24) & 0xFFu) >> 7) << 15);
}
