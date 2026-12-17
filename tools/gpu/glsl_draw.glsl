// ---- draw: one invocation per pixel, primitives of the pixel's 16x16 tile in submission order ----
layout(local_size_x = 16, local_size_y = 16) in;

struct HPrim
{
    uint type;   // 0 point, 2 sprite, 3 triangle
    uint state;
    int bx0, by0, bx1, by1; // pixels the primitive can touch (scissor-clipped, inclusive)
    float fx0, fy0, fx1, fy1, fx2, fy2;
    float winding, invAbsDenom;
    uint rgba0, rgba1, rgba2;
    float s0, s1, s2, t0, t1, t2, q0, q1, q2;
    uint uv0, uv1, uv2;
    uint fog0, fog1, fog2;
    uint z0lo, z0hi, z1lo, z1hi, z2lo, z2hi;
};

struct HState
{
    uint fbp, fbw, fpsm, fbmsk;
    uint zbp, zpsm, zmask, ztest;
    uint scx0, scx1, scy0, scy1;
    uint tbp0, tbw, tpsm, tcctfx;
    uint cpsm, csm, csa, wrapUV;
    uint minU, maxU, minV, maxV;
    uint texW, texH, flags, alphaReg;
    uint testReg, texa, fogcol, clutSlot;
};
// flags
const uint F_IIP = 1u, F_TME = 2u, F_FGE = 4u, F_ABE = 8u, F_FST = 16u, F_LINEAR = 32u, F_PABE = 64u, F_FBA = 128u, F_SNAP = 256u;

layout(std430, binding = 1) readonly buffer HPrims { HPrim prims[]; };
layout(std430, binding = 2) readonly buffer HStates { HState states[]; };
layout(std430, binding = 3) readonly buffer HClut { uint clut[]; }; // 512 16-bit entries, one per uint
layout(std430, binding = 4) readonly buffer HTiles { uvec4 tiles[]; }; // x, y, first, count
layout(std430, binding = 6) readonly buffer HTileList { uint tileList[]; };

uint clampU8(int v) { return uint(clamp(v, 0, 255)); }

uint applyTexa(uint texa, uint psm, uint texel)
{
    if (psm == 0x00u)
        return texel;
    uint r = texel & 0xFFu, g = (texel >> 8) & 0xFFu, b = (texel >> 16) & 0xFFu;
    bool rgbZero = r == 0u && g == 0u && b == 0u;
    uint a = (texel >> 24) & 0xFFu;
    uint ta0 = texa & 0xFFu, aem = (texa >> 8) & 1u, ta1 = (texa >> 16) & 0xFFu;
    if (psm == 0x01u)
        a = (aem != 0u && rgbZero) ? 0u : ta0;
    else if (psm == 0x02u || psm == 0x0Au)
        a = (a & 0x80u) != 0u ? ta1 : ((aem != 0u && rgbZero) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24);
}

bool isFourBit(uint psm) { return psm == 0x14u || psm == 0x24u || psm == 0x2Cu; }
bool isEightBit(uint psm) { return psm == 0x13u || psm == 0x1Bu; }

uint lookupClut(HState st, uint index)
{
    bool sixteen = st.cpsm == 0x02u || st.cpsm == 0x0Au;
    uint csaMask = sixteen ? 0x1Fu : 0x0Fu;
    uint clutBase = (st.csa & csaMask) << 4;
    uint srcIdx = isFourBit(st.tpsm) ? (index & 0x0Fu) : index;
    uint ci = (clutBase + srcIdx) & (sixteen ? 0x1FFu : 0x0FFu);
    if (!sixteen && st.csm == 0u && isEightBit(st.tpsm))
    {
        uint block = min((srcIdx & 0xF0u) + clutBase, 240u);
        ci = block + (srcIdx & 0x0Fu);
    }
    uint base = st.clutSlot * 512u;
    if (st.cpsm == 0x00u)
        return applyTexa(st.texa, 0x00u, (clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16));
    if (st.cpsm == 0x01u)
        return applyTexa(st.texa, 0x01u, ((clut[base + ci] & 0xFFFFu) | ((clut[base + ci + 256u] & 0xFFFFu) << 16)) & 0x00FFFFFFu);
    if (sixteen)
        return applyTexa(st.texa, st.cpsm, rgba5551to8888(clut[base + ci] & 0xFFFFu));
    return 0xFFFF00FFu;
}

uint convertTexel(HState st, uint raw)
{
    uint psm = st.tpsm;
    if (isFourBit(psm) || isEightBit(psm))
        return lookupClut(st, raw & 0xFFu);
    switch (psm)
    {
    case 0x00u: case 0x30u: case 0x01u: case 0x31u:
        return applyTexa(st.texa, psm, raw);
    case 0x02u: case 0x0Au: case 0x32u: case 0x3Au:
        return applyTexa(st.texa, psm, rgba5551to8888(raw));
    }
    return 0xFFFF00FFu;
}

uint fetchTexel(HState st, int u, int v)
{
    uint raw = (st.flags & F_SNAP) != 0u ? readPxSnap(st.tpsm, st.tbp0, st.tbw, uint(u), uint(v))
                                          : readPx(st.tpsm, st.tbp0, st.tbw, uint(u), uint(v));
    return convertTexel(st, raw);
}

int wrapCoord(int c, int size, uint mode, uint rmin, uint rmax)
{
    switch (mode & 3u)
    {
    case 0u: return int(uint(c) & uint(size - 1));
    case 1u: return clamp(c, 0, size - 1);
    case 2u: return min(max(c, int(rmin)), int(rmax));
    default: return int((uint(c) & rmin) | rmax);
    }
}

uint lerpChannel(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    precise float top = float(c00) + (float(c10) - float(c00)) * fx;
    precise float bottom = float(c01) + (float(c11) - float(c01)) * fx;
    precise float v = top + (bottom - top) * fy;
    float rounded = v >= 0.0 ? floor(v + 0.5) : -floor(-v + 0.5);
    return clampU8(int(rounded));
}

uint sampleTexture(HState st, float texUf, float texVf)
{
    int texW = int(st.texW), texH = int(st.texH);
    uint wrapU = st.wrapUV & 3u, wrapV = (st.wrapUV >> 2) & 3u;
    if ((st.flags & F_LINEAR) == 0u)
    {
        int u = wrapCoord(int(texUf), texW, wrapU, st.minU, st.maxU);
        int v = wrapCoord(int(texVf), texH, wrapV, st.minV, st.maxV);
        return fetchTexel(st, u, v);
    }
    float su = texUf - 0.5, sv = texVf - 0.5;
    int cu = int(floor(su)), cv = int(floor(sv));
    float fx = su - float(cu), fy = sv - float(cv);
    int u0 = wrapCoord(cu, texW, wrapU, st.minU, st.maxU), u1 = wrapCoord(cu + 1, texW, wrapU, st.minU, st.maxU);
    int v0 = wrapCoord(cv, texH, wrapV, st.minV, st.maxV), v1 = wrapCoord(cv + 1, texH, wrapV, st.minV, st.maxV);
    uint c00 = fetchTexel(st, u0, v0), c10 = fetchTexel(st, u1, v0), c01 = fetchTexel(st, u0, v1), c11 = fetchTexel(st, u1, v1);
    uint outc = 0u;
    for (uint sh = 0u; sh < 32u; sh += 8u)
        outc |= lerpChannel((c00 >> sh) & 0xFFu, (c10 >> sh) & 0xFFu, (c01 >> sh) & 0xFFu, (c11 >> sh) & 0xFFu, fx, fy) << sh;
    return outc;
}

float fabsQ(float q) { return abs(q) > 1.0e-8 ? q : 1.0; }

// combineTexture: returns RGBA
uvec4 combineTexture(HState st, uvec4 vc, uint texel)
{
    uint tr = texel & 0xFFu, tg = (texel >> 8) & 0xFFu, tb = (texel >> 16) & 0xFFu, ta = (texel >> 24) & 0xFFu;
    bool hasA = (st.tcctfx & 0xFFu) != 0u;
    uint tfx = st.tcctfx >> 8;
    uvec4 o;
    if (tfx == 0u)
        o = uvec4(clampU8(int((tr * vc.r) >> 7)), clampU8(int((tg * vc.g) >> 7)), clampU8(int((tb * vc.b) >> 7)),
                  hasA ? clampU8(int((ta * vc.a) >> 7)) : vc.a);
    else if (tfx == 2u)
        o = uvec4(clampU8(int(((tr * vc.r) >> 7) + vc.a)), clampU8(int(((tg * vc.g) >> 7) + vc.a)), clampU8(int(((tb * vc.b) >> 7) + vc.a)),
                  hasA ? clampU8(int(ta + vc.a)) : vc.a);
    else if (tfx == 3u)
        o = uvec4(clampU8(int(((tr * vc.r) >> 7) + vc.a)), clampU8(int(((tg * vc.g) >> 7) + vc.a)), clampU8(int(((tb * vc.b) >> 7) + vc.a)),
                  hasA ? ta : vc.a);
    else
        o = uvec4(tr, tg, tb, hasA ? ta : vc.a);
    return o;
}

bool passesAlphaTest(uint testReg, uint alpha)
{
    if ((testReg & 1u) == 0u)
        return true;
    uint atst = (testReg >> 1) & 7u, aref = (testReg >> 4) & 0xFFu;
    switch (atst)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return alpha < aref;
    case 3u: return alpha <= aref;
    case 4u: return alpha == aref;
    case 5u: return alpha >= aref;
    case 6u: return alpha > aref;
    default: return alpha != aref;
    }
}

uint uvU(uint uv) { return uv & 0xFFFFu; }
uint uvV(uint uv) { return uv >> 16; }

// WritePixelFor() of gs_cpu_backend.cpp
void writePixel(HState st, int x, int y, uint z, uvec4 c, uint fog)
{
    if (x < int(st.scx0) || x > int(st.scx1) || y < int(st.scy0) || y > int(st.scy1))
        return;
    if ((st.flags & F_FGE) != 0u)
    {
        uint inv = 255u - fog;
        c.r = ((fog * c.r) >> 8) + ((inv * (st.fogcol & 0xFFu)) >> 8);
        c.g = ((fog * c.g) >> 8) + ((inv * ((st.fogcol >> 8) & 0xFFu)) >> 8);
        c.b = ((fog * c.b) >> 8) + ((inv * ((st.fogcol >> 16) & 0xFFu)) >> 8);
        c.rgb &= uvec3(0xFFu);
    }
    uint fpsm = st.fpsm;
    bool writeRgb = true, writeAlpha = true, writeDepth = true;
    if (!passesAlphaTest(st.testReg, c.a))
    {
        uint afail = (st.testReg >> 12) & 3u;
        if (afail == 1u) { writeDepth = false; }
        else if (afail == 2u) { writeRgb = false; writeAlpha = false; }
        else if (afail == 3u) { writeDepth = false; if (fpsm == 0x00u) writeAlpha = false; }
        else return;
    }
    bool writesFb = writeRgb || writeAlpha;
    if (!writesFb && !writeDepth)
        return;
    bool abe = (st.flags & F_ABE) != 0u;
    bool preserveDstAlpha = writeRgb && !writeAlpha && fpsm == 0x00u;
    bool date = ((st.testReg >> 14) & 1u) != 0u;
    bool dateRead = date && (fpsm == 0x00u || fpsm == 0x02u || fpsm == 0x0Au);
    bool fb16 = fpsm == 0x02u || fpsm == 0x0Au || fpsm == 0x32u || fpsm == 0x3Au;
    bool frmw = dateRead || (writesFb && (st.fbmsk != 0u || abe || preserveDstAlpha));
    uint rawFb = 0u, fbrgba = 0u;
    if (frmw)
    {
        rawFb = readPx(fpsm, st.fbp, st.fbw, uint(x), uint(y));
        fbrgba = rawFb;
        if (fb16)
            fbrgba = rgba5551to8888(fbrgba);
        else if (fpsm == 0x01u)
            fbrgba |= 0x80000000u;
    }
    if (date)
    {
        bool datm = ((st.testReg >> 15) & 1u) != 0u;
        if (fpsm == 0x00u && (((rawFb >> 31) & 1u) != 0u) != datm) return;
        if ((fpsm == 0x02u || fpsm == 0x0Au) && (((rawFb >> 15) & 1u) != 0u) != datm) return;
    }
    uint zt = st.ztest;
    if (zt == 0u) return;
    if (zt >= 2u)
    {
        uint stored = readPx(st.zpsm, st.zbp, st.fbw, uint(x), uint(y));
        if (zt == 2u ? !(z >= stored) : !(z > stored)) return;
    }
    if (writesFb)
    {
        if (abe && !((st.flags & F_PABE) != 0u && (c.a & 0x80u) == 0u))
        {
            ivec4 d = ivec4(int(fbrgba & 0xFFu), int((fbrgba >> 8) & 0xFFu), int((fbrgba >> 16) & 0xFFu), int((fbrgba >> 24) & 0xFFu));
            ivec3 s = ivec3(c.rgb);
            uint asel = st.alphaReg & 3u, bsel = (st.alphaReg >> 2) & 3u, csel = (st.alphaReg >> 4) & 3u, dsel = (st.alphaReg >> 6) & 3u;
            int fix = int((st.alphaReg >> 8) & 0xFFu);
            ivec3 A = asel == 0u ? s : asel == 1u ? d.rgb : ivec3(0);
            ivec3 B = bsel == 0u ? s : bsel == 1u ? d.rgb : ivec3(0);
            ivec3 D = dsel == 0u ? s : dsel == 1u ? d.rgb : ivec3(0);
            int C = csel == 0u ? int(c.a) : csel == 1u ? d.a : fix;
            ivec3 res = (((A - B) * C) >> 7) + D;
            c.r = clampU8(res.r); c.g = clampU8(res.g); c.b = clampU8(res.b);
        }
        if (writeAlpha && (st.flags & F_FBA) != 0u)
            c.a |= 0x80u;
        uint pixel = c.r | (c.g << 8) | (c.b << 16) | (c.a << 24);
        if (st.fbmsk != 0u)
            pixel = (pixel & ~st.fbmsk) | (fbrgba & st.fbmsk);
        if (preserveDstAlpha)
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        if (fb16)
            pixel = rgba8888to5551(pixel);
        writePx(fpsm, st.fbp, st.fbw, uint(x), uint(y), pixel);
    }
    if (writeDepth && st.zmask == 0u)
        writePx(st.zpsm, st.zbp, st.fbw, uint(x), uint(y), z);
}

uvec4 unpackRgba(uint c) { return uvec4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24); }
double zOf(uint lo, uint hi) { return packDouble2x32(uvec2(lo, hi)); }
// static_cast<u32>(double) as x86-64 GCC does it (through a 64-bit integer)
uint u32OfDouble(double d) { return d >= 0.0lf ? uint(d) : uint(int(d)); }

void drawPrim(HPrim p, int x, int y)
{
    HState st = states[p.state];
    bool tme = (st.flags & F_TME) != 0u;
    bool fst = (st.flags & F_FST) != 0u;
    if (p.type == 3u) // triangle
    {
        precise float px = float(x) + 0.5, py = float(y) + 0.5;
        precise float w0 = (((p.fy1 - p.fy2) * (px - p.fx2) + (p.fx2 - p.fx1) * (py - p.fy2)) * p.winding) * p.invAbsDenom;
        precise float w1 = (((p.fy2 - p.fy0) * (px - p.fx2) + (p.fx0 - p.fx2) * (py - p.fy2)) * p.winding) * p.invAbsDenom;
        precise float w2 = 1.0 - w0 - w1;
        const float eps = 1.0e-4;
        if (w0 < -eps || w1 < -eps || w2 < -eps)
            return;
        double z = zOf(p.z0lo, p.z0hi) * double(w0) + zOf(p.z1lo, p.z1hi) * double(w1) + zOf(p.z2lo, p.z2hi) * double(w2);
        uvec4 c;
        uvec4 c0 = unpackRgba(p.rgba0), c1 = unpackRgba(p.rgba1), c2 = unpackRgba(p.rgba2);
        if ((st.flags & F_IIP) != 0u)
        {
            precise vec4 ci = vec4(c0) * w0 + vec4(c1) * w1 + vec4(c2) * w2;
            c = uvec4(clampU8(int(ci.r)), clampU8(int(ci.g)), clampU8(int(ci.b)), clampU8(int(ci.a)));
        }
        else
            c = c2;
        if (tme)
        {
            float texUf, texVf;
            if (fst)
            {
                precise float fu = float(uvU(p.uv0)) * w0 + float(uvU(p.uv1)) * w1 + float(uvU(p.uv2)) * w2;
                precise float fv = float(uvV(p.uv0)) * w0 + float(uvV(p.uv1)) * w1 + float(uvV(p.uv2)) * w2;
                texUf = float(uint(int(fu)) & 0xFFFFu) / 16.0;
                texVf = float(uint(int(fv)) & 0xFFFFu) / 16.0;
            }
            else
            {
                precise float is = p.s0 * w0 + p.s1 * w1 + p.s2 * w2;
                precise float it = p.t0 * w0 + p.t1 * w1 + p.t2 * w2;
                precise float iq = p.q0 * w0 + p.q1 * w1 + p.q2 * w2;
                precise float invQ = 1.0 / fabsQ(iq);
                texUf = is * invQ * float(st.texW);
                texVf = it * invQ * float(st.texH);
            }
            c = combineTexture(st, c, sampleTexture(st, texUf, texVf));
        }
        precise float ffog = float(p.fog0) * w0 + float(p.fog1) * w1 + float(p.fog2) * w2;
        writePixel(st, x, y, u32OfDouble(z + 0.5lf), c, clampU8(int(ffog)));
        return;
    }
    if (p.type == 2u) // sprite (bbox already clipped)
    {
        uvec4 c = unpackRgba(p.rgba1);
        if (tme)
        {
            // fx0/fy0: unclipped origin, fx1/fy1: sprite size, s0/s1: u0f/u1f, t0/t1: v0f/v1f
            precise float tx = (float(x - int(p.fx0)) + 0.5) / p.fx1;
            precise float ty = (float(y - int(p.fy0)) + 0.5) / p.fy1;
            precise float texUf = p.s0 + (p.s1 - p.s0) * tx;
            precise float texVf = p.t0 + (p.t1 - p.t0) * ty;
            float au, av;
            if (fst)
            {
                au = float(uint(clamp(int(texUf * 16.0 + 0.5), 0, 0xFFFF))) / 16.0;
                av = float(uint(clamp(int(texVf * 16.0 + 0.5), 0, 0xFFFF))) / 16.0;
            }
            else
            {
                precise float nu = texUf / float(st.texW);
                precise float nv = texVf / float(st.texH);
                au = nu * 1.0 * float(st.texW);
                av = nv * 1.0 * float(st.texH);
            }
            c = combineTexture(st, c, sampleTexture(st, au, av));
        }
        writePixel(st, x, y, p.z1lo, c, p.fog1);
        return;
    }
    // point (lines arrive as points too): z already converted on the CPU
    writePixel(st, x, y, p.z0lo, unpackRgba(p.rgba0), p.fog0);
}

void main()
{
    uvec4 tile = tiles[gl_WorkGroupID.x];
    int x = int(tile.x * 16u + gl_LocalInvocationID.x);
    int y = int(tile.y * 16u + gl_LocalInvocationID.y);
    for (uint i = 0u; i < tile.w; ++i)
    {
        uint pi = tileList[tile.z + i];
        if (x < prims[pi].bx0 || x > prims[pi].bx1 || y < prims[pi].by0 || y > prims[pi].by1)
            continue;
        drawPrim(prims[pi], x, y);
    }
}
