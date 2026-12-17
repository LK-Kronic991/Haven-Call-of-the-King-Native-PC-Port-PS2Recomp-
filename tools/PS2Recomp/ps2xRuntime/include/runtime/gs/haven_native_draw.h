// haven-local: compact native draw packet shared between native VU1 renderers, GS frontend,
// and the native OpenGL hardware rasterizer.
//
// Native VU1 renderers emit a HavenNativePacketHeader + N HavenNativeVertex structs into the
// ordered GifArbiter stream (bypassing PS2 GIFtag/qword packing and GS::processGIFPacket parsing).
// Ordering with PATH2 GS state registers and PATH3 texture uploads is preserved automatically.
//
// Environment controls:
//   PS2X_NATIVE_GS=0       Disable direct native draw packets (native VU1 emits normal GIF packets).
//   PS2X_VU1_NATIVE_GIF=1  Same (force GIF-packet output for bit-exact VU1 verification).
//   PS2X_NATIVE_GL=0       Disable hardware OpenGL rasterizer (native strips use compute/CPU GS).
#pragma once
#include <cstdint>
#include <cstdlib>

static constexpr uint64_t kHavenNativeMagic0 = 0x574152444E564148ull; // "HAVNDRAW"
static constexpr uint64_t kHavenNativeMagic1 = 0x315654414E564148ull; // "HAVNATV1"

struct HavenNativeVertex
{
    float x, y;      // GS coordinates (fixed-point / 16.0f, before xyoffset subtraction)
    double z;        // GS Z (uint32 stored as double, matching GSVertex::z)
    float s, t, q;   // Perspective texture coordinates (STQ)
    uint32_t rgba;   // Packed R | (G<<8) | (B<<16) | (A<<24)
    uint16_t u, v;   // Fixed-point UV (when FST=1)
    uint8_t fog;     // Fog value
    uint8_t adc;     // Non-zero = suppress triangle kick on this vertex
    uint16_t pad;
};
static_assert(sizeof(HavenNativeVertex) == 40u, "HavenNativeVertex layout");

struct HavenNativePacketHeader
{
    uint64_t magic0;      // kHavenNativeMagic0
    uint64_t magic1;      // kHavenNativeMagic1
    uint32_t primReg;     // 11-bit PRIM register value (applied if pre != 0)
    uint16_t vertexCount; // Number of HavenNativeVertex records immediately following
    uint8_t pre;          // Non-zero if GIFtag PRE bit was set
    uint8_t flags;        // Reserved (0)
};
static_assert(sizeof(HavenNativePacketHeader) == 24u, "HavenNativePacketHeader layout");

inline bool havenNativeDirectGsOn()
{
    static const bool on = []()
    {
        const char *g = std::getenv("PS2X_NATIVE_GS");
        if (g && g[0] == '0')
            return false;
        const char *gif = std::getenv("PS2X_VU1_NATIVE_GIF");
        if (gif && gif[0] != '0')
            return false;
        return true;
    }();
    return on;
}

inline bool havenNativeGlOn()
{
    static const bool on = []()
    {
        const char *v = std::getenv("PS2X_NATIVE_GL");
        return !(v && v[0] == '0');
    }();
    return on;
}
