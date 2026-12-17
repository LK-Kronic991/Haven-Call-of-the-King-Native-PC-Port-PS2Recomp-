// haven-local: DLL.DAT level-module support (installed by tools/apply_runtime_patches.py).
//
// Haven loads its level code (levthrone.elf, levoasis.elf, ...) from DLL.DAT into the level
// buffer at whatever address happens to be free, then relocates it there. Recompiled code can't
// move, so tools/dll_link.py gave every module a fixed home above 32MB (the runtime has 64MB of
// guest RAM; the game itself still sees 32MB) and recompiled the modules at those addresses.
// This hook sits in front of snDllLoaded(): it copies the freshly-read, still unrelocated module
// to its fixed home and lets the game's own relocator and init run there.
#include "ps2_runtime_macros.h"
#include "haven_dll_table.h"
#include <cstring>
#include <cstdio>

void snDllLoaded_0x328e28(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

namespace
{
    uint32_t havenRd32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t v = 0;
        std::memcpy(&v, rdram + (addr & PS2_RAM_MASK), 4);
        return v;
    }

    void havenWr32(uint8_t *rdram, uint32_t addr, uint32_t v)
    {
        std::memcpy(rdram + (addr & PS2_RAM_MASK), &v, 4);
    }

    void havenSnDllLoadedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t data = GPR_U32(ctx, 4) & 0x1FFFFFFFu;
        const uint32_t record = GPR_U32(ctx, 5) & 0x1FFFFFFFu;

        const HavenDllModule *mod = nullptr;
        if (data < PS2_RAM_SIZE - 0x40u && havenRd32(rdram, data) == 0x31524E53u) // "SNR1"
        {
            const uint32_t nameOff = havenRd32(rdram, data + 0x14u);
            char name[64] = {};
            if (nameOff < 0x40000u)
            {
                for (uint32_t i = 0; i + 1 < sizeof(name); ++i)
                {
                    const char c = static_cast<char>(rdram[(data + nameOff + i) & PS2_RAM_MASK]);
                    if (c == 0)
                        break;
                    name[i] = c;
                }
            }
            for (const HavenDllModule &m : kHavenDllModules)
            {
                if (std::strcmp(m.name, name) == 0)
                {
                    mod = &m;
                    break;
                }
            }
            if (mod == nullptr)
                std::fprintf(stderr, "[haven-dll] WARNING: unknown module '%s' at 0x%x - it has no recompiled code\n", name, data);
        }

        if (mod != nullptr && data != mod->base)
        {
            uint32_t bytes = mod->reserve;
            if (record != 0u)
            {
                const uint32_t loaded = havenRd32(rdram, record + 8u);
                if (loaded != 0u && loaded < bytes)
                    bytes = loaded;
            }
            std::memset(rdram + mod->base, 0, mod->reserve);
            std::memmove(rdram + mod->base, rdram + data, bytes);
            SET_GPR_U32(ctx, 4, mod->base);
            if (record != 0u)
                havenWr32(rdram, record + 4u, mod->base);
            std::fprintf(stderr, "[haven-dll] %s: loaded at 0x%x, moved to its fixed home 0x%x (%u bytes)\n",
                         mod->name, data, mod->base, bytes);
        }

        snDllLoaded_0x328e28(rdram, ctx, runtime);
        if (mod != nullptr)
            std::fprintf(stderr, "[haven-dll] %s: snDllLoaded returned %d\n", mod->name, static_cast<int>(GPR_U32(ctx, 2)));
    }
}


// haven-local probe: planet ("fractal patch") camera near/far, to find why space objects get a broken
// depth range. Logs the first calls and then one in 500.
void NuFPatchUpdateCameraNearFar_0x16f388(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuCameraSetProjectionMtx_0x1166d0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuCameraSetEx_0x114c90(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
void NuMtxMulH_0x109a78(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
namespace
{
    void havenProbeNearFar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned calls = 0;
        ++calls;
        if (calls <= 60 || calls % 500 == 0)
            std::fprintf(stderr, "[haven-probe] NuFPatchUpdateCameraNearFar #%u near=%g far=%g (caller 0x%x)\n", calls, ctx->f[12], ctx->f[13],
                         static_cast<unsigned>(GPR_U32(ctx, 31)));
        NuFPatchUpdateCameraNearFar_0x16f388(rdram, ctx, runtime);
    }

    // haven-local probe: NuCameraSetProjectionMtx(mtx, fov, aspect, near, far) - logs new argument sets
    // (and the depth scale far/(far-near) it will build) when they change.
    void havenProbeProjection(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned calls = 0, shown = 0;
        static float last[4] = {0, 0, 0, 0};
        ++calls;
        const float a[4] = {ctx->f[12], ctx->f[13], ctx->f[14], ctx->f[15]};
        if (std::memcmp(a, last, sizeof(a)) != 0 && shown < 80)
        {
            ++shown;
            std::memcpy(last, a, sizeof(a));
            std::fprintf(stderr, "[haven-probe] NuCameraSetProjectionMtx #%u fov=%g aspect=%g near=%g far=%g -> zscale %g (caller 0x%x)\n", calls,
                         a[0], a[1], a[2], a[3], a[3] / (a[3] - a[2]), static_cast<unsigned>(GPR_U32(ctx, 31)));
        }
        NuCameraSetProjectionMtx_0x1166d0(rdram, ctx, runtime);
    }

    float havenGuestFloat(const uint8_t *rdram, uint32_t address)
    {
        float v;
        std::memcpy(&v, rdram + (address & 0x01FFFFFFu), 4);
        return v;
    }

    // haven-local probe: NuCameraSetEx builds the projection inline from the camera at 0x37b240
    // (+0x40 fov, +0x44 aspect, +0x48 near, +0x4c far) and the value at 0x37b23c. Logs those and the
    // depth entries it stored whenever they change.
    void havenProbeCameraSet(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned calls = 0, shown = 0;
        static float last[8] = {};
        ++calls;
        const uint32_t ra = static_cast<uint32_t>(GPR_U32(ctx, 31));
        NuCameraSetEx_0x114c90(rdram, ctx, runtime);
        const float v[8] = {havenGuestFloat(rdram, 0x37b280u), havenGuestFloat(rdram, 0x37b284u), havenGuestFloat(rdram, 0x37b288u),
                            havenGuestFloat(rdram, 0x37b28cu), havenGuestFloat(rdram, 0x37b23cu), havenGuestFloat(rdram, 0x61dfa0u + 0x28u),
                            havenGuestFloat(rdram, 0x61dfa0u + 0x38u), havenGuestFloat(rdram, 0x61dfa0u + 0x2cu)};
        if (std::memcmp(v, last, sizeof(v)) != 0 && shown < 120)
        {
            ++shown;
            std::memcpy(last, v, sizeof(v));
            std::fprintf(stderr, "[haven-probe] NuCameraSetEx #%u fov=%g aspect=%g near=%g far=%g g37b23c=%g | proj z: [2][2]=%g [3][2]=%g [2][3]=%g (caller 0x%x)\n",
                         calls, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], ra);
        }
    }

    // haven-local probe: NuRndrPatchSphereUV (planets) builds its VU1 matrix as
    // (scale * world) * VPCS with NuMtxMulH. Logs the inputs, the camera matrices and the result.
    void havenDumpMtx(const uint8_t *rdram, const char *name, uint32_t address)
    {
        std::fprintf(stderr, "[haven-mtx] %s @%x", name, address);
        for (uint32_t i = 0; i < 16; ++i)
            std::fprintf(stderr, " %.9g", havenGuestFloat(rdram, address + i * 4u));
        std::fprintf(stderr, "\n");
    }
    void havenProbeMtxMulH(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned seen = 0, shown = 0;
        const uint32_t ra = static_cast<uint32_t>(GPR_U32(ctx, 31));
        const uint32_t dst = GPR_U32(ctx, 4), a = GPR_U32(ctx, 5), b = GPR_U32(ctx, 6);
        const bool first = ra == 0x17f4a0u, second = ra == 0x17f4b8u;
        bool show = false;
        if (first || second)
        {
            if (first)
                ++seen;
            show = shown < 60 && (seen <= 3 || seen % 150 == 0);
        }
        if (show)
        {
            ++shown;
            std::fprintf(stderr, "[haven-mtx] ---- sphere #%u %s call\n", seen, first ? "first" : "second");
            havenDumpMtx(rdram, "a", a);
            havenDumpMtx(rdram, "b", b);
            if (second)
            {
                havenDumpMtx(rdram, "cam", 0x37b240u);
                havenDumpMtx(rdram, "view", 0x61df60u);
                havenDumpMtx(rdram, "proj", 0x61dfa0u);
                havenDumpMtx(rdram, "clip", 0x61e0a0u);
                havenDumpMtx(rdram, "vpcs", 0x61e120u);
                havenDumpMtx(rdram, "pcs", 0x61e160u);
                std::fprintf(stderr, "[haven-mtx] camparams fov=%.9g aspect=%.9g near=%.9g far=%.9g g=%.9g\n", havenGuestFloat(rdram, 0x37b280u),
                             havenGuestFloat(rdram, 0x37b284u), havenGuestFloat(rdram, 0x37b288u), havenGuestFloat(rdram, 0x37b28cu), havenGuestFloat(rdram, 0x37b23cu));
            }
        }
        NuMtxMulH_0x109a78(rdram, ctx, runtime);
        if (show)
            havenDumpMtx(rdram, "out", dst);
    }
}

#include "haven_native_pc_menu.inl" // haven-local (patch 37 / Item #19)
#include "haven_view_distance_hooks.inl" // haven-local: far clip, terrain, cull, LOD & fog multipliers

static void havenInstallDllHook(PS2Runtime &runtime)
{
    havenInstallNativePcMenuHooks(runtime); // haven-local (Item #19): native Haven PC SETTINGS menu
    havenInstallViewDistanceHooks(runtime); // haven-local: draw distance, LOD & fog multipliers
    runtime.registerFunction(0x1166d0u, havenProbeProjection); // haven-local probe
    runtime.registerFunction(0x109a78u, havenProbeMtxMulH); // haven-local probe (planet matrices)
    if (runtime.registerFunction(0x328e28u, havenSnDllLoadedHook))
        std::fprintf(stderr, "[haven-dll] hook installed: %zu modules, fixed region 0x%x-0x%x\n",
                     sizeof(kHavenDllModules) / sizeof(kHavenDllModules[0]), kHavenDllRegionBase, kHavenDllRegionEnd);
    else
        std::fprintf(stderr, "[haven-dll] ERROR: could not hook snDllLoaded\n");
}
