// ---- pending CPU writes: one entry per 32-bit word (word, value, mask) ----
#ifdef HAVEN_MASKWRITE
layout(local_size_x = 64) in;
layout(std430, binding = 1) readonly buffer HWrites { uvec4 entries[]; };
uniform uint uCount;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uCount) return;
    uvec4 e = entries[i];
    vram[e.x] = (vram[e.x] & ~e.z) | (e.y & e.z);
}
#endif

// ---- CLUT load (LoadClutUnlocked) ----
#ifdef HAVEN_CLUT
layout(local_size_x = 64) in;
layout(std430, binding = 3) buffer HClut { uint clut[]; };
uniform uvec4 uA; // cpsm, cbp, csm, csa
uniform uvec4 uB; // fourBit, cbw, cou, cov
uniform uint uSlot;
void main()
{
    uint entry = gl_GlobalInvocationID.x;
    uint cpsm = uA.x, cbp = uA.y, csm = uA.z, csa = uA.w;
    bool fourBit = uB.x != 0u;
    bool sixteen = cpsm == 0x02u || cpsm == 0x0Au;
    bool thirtyTwo = cpsm == 0x00u || cpsm == 0x01u;
    uint entryCount = fourBit ? 16u : 256u;
    uint csaMask = sixteen ? 0x1Fu : 0x0Fu;
    uint destBase = (csa & csaMask) << 4;
    bool suffix = csm == 0u && thirtyTwo && !fourBit;
    uint first = suffix ? destBase : 0u;
    if (entry < first || entry >= entryCount) return;
    uint sx, sy, sw = 1u;
    if (csm == 0u)
    {
        uint si = (entry & ~0x18u) | ((entry & 0x08u) << 1) | ((entry & 0x10u) >> 1);
        sx = si & 0x0Fu;
        sy = si >> 4;
    }
    else
    {
        sw = uB.y != 0u ? uB.y : 1u;
        sx = (uB.z << 4) + entry;
        sy = uB.w;
    }
    uint raw = readPx(cpsm, cbp, sw, sx, sy);
    uint dest = (suffix ? entry : destBase + entry) & (sixteen ? 0x1FFu : 0x0FFu);
    uint base = uSlot * 512u;
    if (sixteen)
        clut[base + dest] = raw & 0xFFFFu;
    else
    {
        clut[base + dest] = raw & 0xFFFFu;
        clut[base + dest + 256u] = raw >> 16;
    }
}
#endif

// ---- local -> local transfer (reads the snapshot taken just before) ----
#ifdef HAVEN_L2L
layout(local_size_x = 64) in;
uniform uvec4 uS; // spsm, sbp, sbw, ssax
uniform uvec4 uD; // dpsm, dbp, dbw, dsax
uniform uvec4 uR; // rrw, rrh, dir, ssay | dsay << 16
void main()
{
    uint pixel = gl_GlobalInvocationID.x;
    uint rrw = uR.x, rrh = uR.y;
    if (pixel >= rrw * rrh) return;
    uint x = pixel % rrw, y = pixel / rrw;
    if ((uR.z & 2u) != 0u) x = rrw - x - 1u;
    if ((uR.z & 1u) != 0u) y = rrh - y - 1u;
    uint v = readPxSnap(uS.x, uS.y, uS.z, x + uS.w, y + (uR.w & 0xFFFFu));
    writePx(uD.x, uD.y, uD.z, x + uD.w, y + (uR.w >> 16), v);
}
#endif

// ---- framebuffer clear (ClearFramebufferNow) ----
#ifdef HAVEN_CLEAR
layout(local_size_x = 16, local_size_y = 16) in;
uniform uvec4 uF; // psm, fbp(block), fbw, source
uniform uvec4 uRect; // x0, y0, x1, y1
uniform uint uMask;
void main()
{
    uint x = uRect.x + gl_GlobalInvocationID.x, y = uRect.y + gl_GlobalInvocationID.y;
    if (x > uRect.z || y > uRect.w) return;
    bool sixteen = uF.x == 0x02u || uF.x == 0x0Au;
    uint pixel = uF.w;
    if (uMask != 0u)
        pixel = (pixel & ~uMask) | (readPx(uF.x, uF.y, uF.z, x, y) & uMask);
    writePx(uF.x, uF.y, uF.z, x, y, sixteen ? (pixel & 0xFFFFu) : pixel);
}
#endif

// ---- snapshot copy: snapv[first .. first+count) = vram[...] ----
#ifdef HAVEN_COPY
layout(local_size_x = 256) in;
uniform uint uFirst;
uniform uint uCount;
void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i < uCount)
        snapv[uFirst + i] = vram[uFirst + i];
}
#endif

// ---- host -> local image data (UploadImage), several transfers' pieces per dispatch ----
// One invocation per pixel. Segment s covers invocations [segs[2s].x, segs[2s+2].x); pieces never overlap
// in memory (the C++ side flushes first), so their order inside a dispatch doesn't matter.
#ifdef HAVEN_UPLOAD
layout(local_size_x = 64) in;
layout(std430, binding = 1) readonly buffer HUpData { uint updata[]; };
layout(std430, binding = 2) readonly buffer HUpSegs { uvec4 segs[]; }; // 2 per segment
uniform uint uSegCount;
uniform uint uTotal;
void main()
{
    uint gid = gl_GlobalInvocationID.x;
    if (gid >= uTotal) return;
    uint lo = 0u, hi = uSegCount - 1u;
    while (lo < hi)
    {
        uint mid = (lo + hi + 1u) >> 1;
        if (segs[mid * 2u].x <= gid) lo = mid; else hi = mid - 1u;
    }
    uvec4 a = segs[lo * 2u];     // first invocation, psm | inBits << 8, dbp, dbw
    uvec4 b = segs[lo * 2u + 1u]; // dsax | dsay << 16, rrw, first pixel of the transfer, data word offset
    uint i = gid - a.x;
    uint psm = a.y & 0xFFu, inBits = a.y >> 8;
    uint p = b.z + i;
    uint x = (b.x & 0xFFFFu) + p % b.y;
    uint y = (b.x >> 16) + p / b.y;
    uint bitOff = i * inBits;
    uint w = b.w + (bitOff >> 5), sh = bitOff & 31u;
    uint v = updata[w] >> sh;
    if (sh + inBits > 32u)
        v |= updata[w + 1u] << (32u - sh);
    if (inBits < 32u)
        v &= (1u << inBits) - 1u;
    writePx(psm, a.z, a.w, x, y, v);
}
#endif
