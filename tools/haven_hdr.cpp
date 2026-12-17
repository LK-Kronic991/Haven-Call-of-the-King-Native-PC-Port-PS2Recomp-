// haven-local: HDR output through a Direct3D 11 swap chain, because OpenGL windows have no HDR mode on Windows.
//
// The finished 8-bit picture (and the same picture with the FPS counter on top) is turned into scRGB (16-bit float,
// 1.0 = 80 nits) by one shader, straight into a Direct3D texture shared through WGL_NV_DX_interop2, then shown in a
// child window that covers the game window and lets all input through.
//
// Look: normal white stays at "paper" nits. Only pixels that are nearly full brightness in the 3D scene are lifted,
// up to the screen's peak, and less so where a large area is bright (sky, snow), so nothing glares. 2D text, dials and
// menus (hud mask), overlays and movies are never lifted.
//
// For testing: PS2X_HDR_FORCE=1 runs it on a screen without HDR; PS2X_HDR_DUMP=<file> saves a frame as float RGBA whenever the
// file does not exist.
#ifndef _WIN32
#include "haven_hdr.h"
bool havenHdrBegin(void *, HavenHdrLoader, bool, int, int) { return false; }
void havenHdrPictureDone() {}
void havenHdrPresent(const HavenHdrPicture &, const HavenHdrLook &, int) {}
#else
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include <initializer_list>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "haven_hdr.h"

namespace
{
    using uint = unsigned;

    // ---- OpenGL, only what is used here ----
#define HDR_GL(X)                                                                  \
    X(void, GenFramebuffers, (int, uint *))                                        \
    X(void, BindFramebuffer, (uint, uint))                                         \
    X(void, FramebufferTexture2D, (uint, uint, uint, uint, int))                   \
    X(uint, CheckFramebufferStatus, (uint))                                        \
    X(void, BlitFramebuffer, (int, int, int, int, int, int, int, int, uint, uint)) \
    X(void, GenTextures, (int, uint *))                                            \
    X(void, DeleteTextures, (int, const uint *))                                   \
    X(void, BindTexture, (uint, uint))                                             \
    X(void, ActiveTexture, (uint))                                                 \
    X(void, TexImage2D, (uint, int, int, int, int, int, uint, uint, const void *)) \
    X(void, TexParameteri, (uint, uint, int))                                      \
    X(void, GenerateMipmap, (uint))                                                \
    X(uint, CreateShader, (uint))                                                  \
    X(void, ShaderSource, (uint, int, const char *const *, const int *))           \
    X(void, CompileShader, (uint))                                                 \
    X(void, GetShaderiv, (uint, uint, int *))                                      \
    X(void, GetShaderInfoLog, (uint, int, int *, char *))                          \
    X(uint, CreateProgram, (void))                                                 \
    X(void, AttachShader, (uint, uint))                                            \
    X(void, LinkProgram, (uint))                                                   \
    X(void, GetProgramiv, (uint, uint, int *))                                     \
    X(void, UseProgram, (uint))                                                    \
    X(int, GetUniformLocation, (uint, const char *))                               \
    X(void, Uniform1i, (int, int))                                                 \
    X(void, Uniform4f, (int, float, float, float, float))                          \
    X(void, GenVertexArrays, (int, uint *))                                        \
    X(void, BindVertexArray, (uint))                                               \
    X(void, DrawArrays, (uint, int, int))                                          \
    X(void, Viewport, (int, int, int, int))                                        \
    X(void, Enable, (uint))                                                        \
    X(void, Disable, (uint))                                                       \
    X(void, ReadPixels, (int, int, int, int, uint, uint, void *))
    struct Gl
    {
#define X(r, n, a) r(__stdcall *n) a = nullptr;
        HDR_GL(X)
#undef X
        HANDLE(__stdcall *DXOpenDevice)(void *) = nullptr;
        BOOL(__stdcall *DXCloseDevice)(HANDLE) = nullptr;
        HANDLE(__stdcall *DXRegisterObject)(HANDLE, void *, uint, uint, uint) = nullptr;
        BOOL(__stdcall *DXUnregisterObject)(HANDLE, HANDLE) = nullptr;
        BOOL(__stdcall *DXLockObjects)(HANDLE, int, HANDLE *) = nullptr;
        BOOL(__stdcall *DXUnlockObjects)(HANDLE, int, HANDLE *) = nullptr;
        bool load(HavenHdrLoader get)
        {
            bool ok = true;
#define X(r, n, a) ok = ((n = reinterpret_cast<r(__stdcall *) a>(get("gl" #n))) != nullptr) && ok;
            HDR_GL(X)
#undef X
#define W(n) ok = ((n = reinterpret_cast<decltype(n)>(get("wgl" #n "NV"))) != nullptr) && ok;
            W(DXOpenDevice) W(DXCloseDevice) W(DXRegisterObject) W(DXUnregisterObject) W(DXLockObjects) W(DXUnlockObjects)
#undef W
            return ok;
        }
    } gl;
    constexpr uint kTex2D = 0x0DE1, kTex0 = 0x84C0, kFbo = 0x8D40, kReadFbo = 0x8CA8, kDrawFbo = 0x8CA9, kColor0 = 0x8CE0,
                   kFboOk = 0x8CD5, kRgba = 0x1908, kFloat = 0x1406, kUByte = 0x1401, kBlend = 0x0BE2, kDepth = 0x0B71,
                   kScissor = 0x0C11, kCull = 0x0B44;

    // ---- What the screen can do, watched from its own thread so that asking Windows never holds up a frame ----
    std::atomic<bool> g_want{false}, g_screenHdr{false}, g_watching{false};
    std::atomic<float> g_screenPeak{0.0f}, g_sdrWhite{200.0f};
    std::atomic<HWND> g_window{nullptr};

    float readSdrWhite(const wchar_t *device)
    {
        UINT32 nPath = 0, nMode = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPath, &nMode) != ERROR_SUCCESS)
            return 0.0f;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPath);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nMode);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPath, paths.data(), &nMode, modes.data(), nullptr) != ERROR_SUCCESS)
            return 0.0f;
        for (UINT32 i = 0; i < nPath; ++i)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
            name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            name.header.size = sizeof(name);
            name.header.adapterId = paths[i].sourceInfo.adapterId;
            name.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS || lstrcmpiW(name.viewGdiDeviceName, device) != 0)
                continue;
            struct
            {
                DISPLAYCONFIG_DEVICE_INFO_HEADER header;
                ULONG level;
            } white{};
            white.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(11); // GET_SDR_WHITE_LEVEL
            white.header.size = sizeof(white);
            white.header.adapterId = paths[i].targetInfo.adapterId;
            white.header.id = paths[i].targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS)
                return static_cast<float>(white.level) * 80.0f / 1000.0f;
        }
        return 0.0f;
    }

    HRESULT makeFactory(IDXGIFactory2 **out)
    {
        static const auto create = reinterpret_cast<HRESULT(WINAPI *)(REFIID, void **)>(
            reinterpret_cast<void *>(GetProcAddress(LoadLibraryA("dxgi.dll"), "CreateDXGIFactory1")));
        return create ? create(__uuidof(IDXGIFactory2), reinterpret_cast<void **>(out)) : E_FAIL;
    }

    void watchScreen()
    {
        IDXGIFactory2 *factory = nullptr;
        HMONITOR last = nullptr;
        for (;; std::this_thread::sleep_for(std::chrono::milliseconds(700)))
        {
            HWND window = g_window.load();
            if (!g_want.load() || !window)
                continue;
            const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
            if (!factory || !factory->IsCurrent() || monitor != last)
            {
                if (factory)
                    factory->Release();
                factory = nullptr;
                if (FAILED(makeFactory(&factory)))
                {
                    factory = nullptr;
                    continue;
                }
                last = monitor;
                bool hdr = false;
                IDXGIAdapter1 *adapter = nullptr;
                for (UINT a = 0; factory->EnumAdapters1(a, &adapter) == S_OK; ++a, adapter->Release())
                {
                    IDXGIOutput *output = nullptr;
                    for (UINT o = 0; adapter->EnumOutputs(o, &output) == S_OK; ++o, output->Release())
                    {
                        IDXGIOutput6 *out6 = nullptr;
                        if (FAILED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&out6))))
                            continue;
                        DXGI_OUTPUT_DESC1 d{};
                        if (SUCCEEDED(out6->GetDesc1(&d)) && d.Monitor == monitor)
                        {
                            hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                            g_screenPeak.store(d.MaxLuminance);
                        }
                        out6->Release();
                    }
                }
                static bool told = false;
                if (!told || hdr != g_screenHdr.load())
                    std::fprintf(stderr, "[haven-hdr] screen: Windows HDR is %s, peak %.0f nits\n", hdr ? "on" : "off", g_screenPeak.load());
                told = true;
                if (!hdr)
                    g_screenHdr.store(false);
                last = monitor;
                if (hdr)
                {
                    MONITORINFOEXW info{};
                    info.cbSize = sizeof(info);
                    const float white = GetMonitorInfoW(monitor, &info) ? readSdrWhite(info.szDevice) : 0.0f;
                    if (white >= 40.0f)
                        g_sdrWhite.store(white);
                    g_screenHdr.store(true);
                }
            }
            else if (g_screenHdr.load()) // the Windows brightness slider may move
            {
                MONITORINFOEXW info{};
                info.cbSize = sizeof(info);
                const float white = GetMonitorInfoW(monitor, &info) ? readSdrWhite(info.szDevice) : 0.0f;
                if (white >= 40.0f)
                    g_sdrWhite.store(white);
            }
        }
    }

    // ---- Shaders ----
    const char *const kVs = R"(#version 330 core
out vec2 uv; // the window, top left = 0,0
void main(){ vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2)); uv = p; gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }
)";
    const char *const kCommon = R"(#version 330 core
in vec2 uv;
out vec4 o;
uniform sampler2D uPic;   // the picture, stored bottom row first
uniform sampler2D uHud;
uniform vec4 uHudRect, uDst, uLook; // uLook: paper nits, peak nits, strength, has world 0..1
vec3 pic(vec2 p){ return texture(uPic, vec2(p.x, 1.0 - p.y)).rgb; }
float bright(vec3 c){ return smoothstep(0.72, 1.0, mix(dot(c, vec3(0.299, 0.587, 0.114)), max(c.r, max(c.g, c.b)), 0.6)); }
float world(vec2 p)
{
    vec2 q = (p - uDst.xy) / (uDst.zw - uDst.xy);
    if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, vec2(1.0)))) return 0.0;
    vec2 h = mix(uHudRect.xy, uHudRect.zw, q), d = 0.75 / vec2(textureSize(uHud, 0));
    float m = max(texture(uHud, h).r, max(max(texture(uHud, h + d).r, texture(uHud, h - d).r),
              max(texture(uHud, h + vec2(d.x, -d.y)).r, texture(uHud, h + vec2(-d.x, d.y)).r)));
    return 1.0 - m;
}
)";
    const char *const kAreaFs = R"(
void main()
{
    vec2 d = 1.0 / vec2(textureSize(uPic, 0));
    float s = bright(pic(uv + d * vec2(-1.0, -1.0))) + bright(pic(uv + d * vec2(1.0, -1.0))) +
              bright(pic(uv + d * vec2(-1.0, 1.0))) + bright(pic(uv + d * vec2(1.0, 1.0)));
    o = vec4(0.25 * s * world(uv), 0.0, 0.0, 1.0);
}
)";
    const char *const kFinalFs = R"(
uniform sampler2D uComp; // picture plus overlays
uniform sampler2D uArea; // bright scene pixels at a quarter size, with mips
uniform int uVivid;
void main()
{
    vec3 c = texture(uComp, vec2(uv.x, 1.0 - uv.y)).rgb, p = pic(uv);
    bool overlay = any(greaterThan(abs(c - p), vec3(0.6 / 255.0)));
    float own = overlay ? 0.0 : bright(p) * world(uv);
    float t = own <= 0.0 ? 0.0 : 0.6 * own + 0.4 * min(textureLod(uArea, uv, 0.0).r, own + 0.15);
    vec2 d = 24.0 / vec2(textureSize(uArea, 0));
    float around = 0.2 * (textureLod(uArea, uv, 5.0).r + textureLod(uArea, uv + d, 5.0).r + textureLod(uArea, uv - d, 5.0).r +
                          textureLod(uArea, uv + vec2(d.x, -d.y), 5.0).r + textureLod(uArea, uv + vec2(-d.x, d.y), 5.0).r);
    float calm = 1.0 - 0.8 * smoothstep(0.08, 0.6, around);
    float paper = uLook.x, peak = max(uLook.y, paper);
    float gain = 1.0 + (peak / paper - 1.0) * uLook.z * uLook.w * calm * t * sqrt(t);
    vec3 lin = pow(c, vec3(2.2));
    if (uVivid != 0) // read the colours as the screen's own wide ones, as an uncalibrated SDR screen does
        lin = mat3(1.2249, -0.0420, -0.0197, -0.2247, 1.0419, -0.0786, 0.0, 0.0, 1.0979) * lin;
    o = vec4(lin * paper * gain / 80.0, 1.0);
}
)";

    template <class T>
    void drop(T *&p)
    {
        if (p)
            p->Release();
        p = nullptr;
    }

    LRESULT CALLBACK pictureProc(HWND w, UINT m, WPARAM a, LPARAM b)
    {
        if (m == WM_NCHITTEST)
            return HTTRANSPARENT;
        if (m == WM_ERASEBKGND)
            return 1;
        return DefWindowProcW(w, m, a, b);
    }

    uint makeProgram(const char *body)
    {
        const auto compile = [](uint type, std::vector<const char *> parts)
        {
            const uint s = gl.CreateShader(type);
            gl.ShaderSource(s, static_cast<int>(parts.size()), parts.data(), nullptr);
            gl.CompileShader(s);
            int good = 0;
            gl.GetShaderiv(s, 0x8B81, &good);
            if (good)
                return s;
            char log[1024] = {};
            gl.GetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[haven-hdr] shader: %s\n", log);
            return 0u;
        };
        const uint v = compile(0x8B31, {kVs}), f = compile(0x8B30, {kCommon, body});
        if (!v || !f)
            return 0;
        const uint p = gl.CreateProgram();
        gl.AttachShader(p, v);
        gl.AttachShader(p, f);
        gl.LinkProgram(p);
        int good = 0;
        gl.GetProgramiv(p, 0x8B82, &good);
        return good ? p : 0u;
    }

    void makeTarget(uint &tex, uint &fbo, int format, uint type, int width, int height, int minFilter)
    {
        if (!tex)
            gl.GenTextures(1, &tex);
        if (!fbo)
            gl.GenFramebuffers(1, &fbo);
        gl.BindTexture(kTex2D, tex);
        gl.TexImage2D(kTex2D, 0, format, width, height, 0, kRgba, type, nullptr);
        gl.TexParameteri(kTex2D, 0x2801, minFilter);
        gl.TexParameteri(kTex2D, 0x2800, 0x2601);
        gl.TexParameteri(kTex2D, 0x2802, 0x812F);
        gl.TexParameteri(kTex2D, 0x2803, 0x812F);
        gl.BindFramebuffer(kFbo, fbo);
        gl.FramebufferTexture2D(kFbo, kColor0, kTex2D, tex, 0);
    }

    struct Output
    {
        bool tried = false, ok = false;
        int w = 0, h = 0;
        HWND parent = nullptr, child = nullptr;
        ID3D11Device *device = nullptr;
        ID3D11DeviceContext *ctx = nullptr;
        IDXGISwapChain1 *chain = nullptr;
        ID3D11Texture2D *shared = nullptr;
        HANDLE glDevice = nullptr, glShared = nullptr;
        uint progArea = 0, progFinal = 0, vao = 0;
        uint texComp = 0, texPic = 0, texArea = 0, texShared = 0, fboComp = 0, fboPic = 0, fboArea = 0, fboShared = 0;
        float worldNow = 0.0f;
        std::chrono::steady_clock::time_point lastPresent{};

        void dropShared()
        {
            if (glShared)
                gl.DXUnregisterObject(glDevice, glShared);
            glShared = nullptr;
            if (texShared)
                gl.DeleteTextures(1, &texShared);
            texShared = 0;
            drop(shared);
        }

        bool makeShared()
        {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = static_cast<UINT>(w);
            d.Height = static_cast<UINT>(h);
            d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&d, nullptr, &shared)))
                return false;
            gl.GenTextures(1, &texShared);
            glShared = gl.DXRegisterObject(glDevice, shared, texShared, kTex2D, 2u /* write only */);
            if (!glShared)
                return false;
            if (!fboShared)
                gl.GenFramebuffers(1, &fboShared);
            if (!gl.DXLockObjects(glDevice, 1, &glShared))
                return false;
            gl.BindFramebuffer(kFbo, fboShared);
            gl.FramebufferTexture2D(kFbo, kColor0, kTex2D, texShared, 0);
            const bool good = gl.CheckFramebufferStatus(kFbo) == kFboOk;
            gl.BindFramebuffer(kFbo, 0);
            gl.DXUnlockObjects(glDevice, 1, &glShared);
            return good;
        }

        bool makeTargets()
        {
            gl.ActiveTexture(kTex0);
            makeTarget(texComp, fboComp, 0x8058, kUByte, w, h, 0x2601);
            makeTarget(texPic, fboPic, 0x8058, kUByte, w, h, 0x2601);
            makeTarget(texArea, fboArea, 0x822D, kFloat, std::max(1, w / 4), std::max(1, h / 4), 0x2703);
            gl.GenerateMipmap(kTex2D);
            const bool good = gl.CheckFramebufferStatus(kFbo) == kFboOk;
            gl.BindFramebuffer(kFbo, 0);
            gl.BindTexture(kTex2D, 0);
            return good;
        }

        bool openDevice(IDXGIFactory2 *factory)
        {
            const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
                reinterpret_cast<void *>(GetProcAddress(LoadLibraryA("d3d11.dll"), "D3D11CreateDevice")));
            IDXGIAdapter1 *adapter = nullptr;
            for (UINT i = 0; create && !glDevice && factory->EnumAdapters1(i, &adapter) == S_OK; ++i, adapter->Release())
            {
                if (FAILED(create(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                  D3D11_SDK_VERSION, &device, nullptr, &ctx)))
                    continue;
                glDevice = gl.DXOpenDevice(device); // only works on the adapter that also runs OpenGL
                if (!glDevice)
                {
                    drop(ctx);
                    drop(device);
                }
            }
            return glDevice != nullptr;
        }

        bool openWindow(IDXGIFactory2 *factory)
        {
            static const ATOM cls = []
            {
                WNDCLASSW c{};
                c.lpfnWndProc = pictureProc;
                c.hInstance = GetModuleHandleW(nullptr);
                c.lpszClassName = L"HavenHdrPicture";
                return RegisterClassW(&c);
            }();
            if (!cls)
                return false;
            child = CreateWindowExW(WS_EX_NOPARENTNOTIFY, L"HavenHdrPicture", L"", WS_CHILD | WS_DISABLED, 0, 0, w, h, parent,
                                    nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!child)
                return false;
            DXGI_SWAP_CHAIN_DESC1 d{};
            d.Width = static_cast<UINT>(w);
            d.Height = static_cast<UINT>(h);
            d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            d.SampleDesc.Count = 1;
            d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            d.BufferCount = 3;
            d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            d.Scaling = DXGI_SCALING_STRETCH;
            if (FAILED(factory->CreateSwapChainForHwnd(device, child, &d, nullptr, nullptr, &chain)))
                return false;
            factory->MakeWindowAssociation(child, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
            IDXGISwapChain3 *c3 = nullptr;
            bool good = false;
            if (SUCCEEDED(chain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&c3))))
            {
                good = SUCCEEDED(c3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709));
                c3->Release();
            }
            IDXGIDevice1 *dx = nullptr;
            if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void **>(&dx))))
            {
                dx->SetMaximumFrameLatency(1); // no extra delay between the pad and the screen
                dx->Release();
            }
            return good;
        }

        const char *open(HWND window, HavenHdrLoader load)
        {
            parent = window;
            if (!gl.load(load))
                return "the graphics driver cannot share pictures between OpenGL and Direct3D";
            if (!progArea)
                progArea = makeProgram(kAreaFs);
            if (!progFinal)
                progFinal = makeProgram(kFinalFs);
            if (!progArea || !progFinal)
                return "shaders";
            if (!vao)
                gl.GenVertexArrays(1, &vao);
            IDXGIFactory2 *factory = nullptr;
            if (FAILED(makeFactory(&factory)))
                return "DXGI";
            const char *error = !openDevice(factory)   ? "no Direct3D device on the OpenGL graphics card"
                                : !openWindow(factory) ? "HDR swap chain"
                                : !makeShared()        ? "shared picture"
                                : !makeTargets()       ? "render targets"
                                                       : nullptr;
            factory->Release();
            return error;
        }

        void close()
        {
            if (glDevice)
            {
                dropShared();
                gl.DXCloseDevice(glDevice);
            }
            glDevice = nullptr;
            drop(chain);
            if (ctx)
            {
                ctx->ClearState();
                ctx->Flush();
            }
            drop(ctx);
            drop(device);
            if (child)
                DestroyWindow(child);
            child = nullptr;
            ok = false;
            worldNow = 0.0f;
        }

        bool resize(int nw, int nh)
        {
            if (nw == w && nh == h)
                return true;
            dropShared();
            w = nw;
            h = nh;
            ctx->ClearState();
            ctx->Flush();
            SetWindowPos(child, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE);
            return SUCCEEDED(chain->ResizeBuffers(0, static_cast<UINT>(w), static_cast<UINT>(h), DXGI_FORMAT_UNKNOWN, 0)) &&
                   makeShared() && makeTargets();
        }
    } out;

    void bindTexture(uint unit, uint tex)
    {
        gl.ActiveTexture(kTex0 + unit);
        gl.BindTexture(kTex2D, tex);
    }
}

bool havenHdrBegin(void *window, HavenHdrLoader load, bool want, int width, int height)
{
    static const bool force = []
    { const char *e = std::getenv("PS2X_HDR_FORCE"); return e && e[0] == '1'; }();
    g_want.store(want);
    g_window.store(static_cast<HWND>(window));
    if (want && !g_watching.exchange(true))
        std::thread(watchScreen).detach();
    if (!want || !window || (!g_screenHdr.load() && !force))
    {
        if (out.ok)
        {
            out.close();
            std::fprintf(stderr, "[haven-hdr] HDR output closed\n");
        }
        out.tried = false;
        return false;
    }
    if (width < 16 || height < 16) // minimised
        return false;
    if (!out.ok)
    {
        if (out.tried)
            return false;
        out.tried = true;
        out.w = width;
        out.h = height;
        const char *error = out.open(static_cast<HWND>(window), load);
        if (error)
        {
            std::fprintf(stderr, "[haven-hdr] HDR is not available (%s); showing the normal picture\n", error);
            out.close();
            return false;
        }
        out.ok = true;
        std::fprintf(stderr, "[haven-hdr] HDR output open: %dx%d, screen peak %.0f nits, Windows white %.0f nits\n",
                     width, height, g_screenPeak.load(), g_sdrWhite.load());
    }
    if (!out.resize(width, height))
    {
        std::fprintf(stderr, "[haven-hdr] the window size change failed; back to the normal picture\n");
        out.close();
        return false;
    }
    gl.BindFramebuffer(kFbo, out.fboComp);
    return true;
}

void havenHdrPictureDone()
{
    gl.BindFramebuffer(kReadFbo, out.fboComp);
    gl.BindFramebuffer(kDrawFbo, out.fboPic);
    gl.BlitFramebuffer(0, 0, out.w, out.h, 0, 0, out.w, out.h, 0x4000, 0x2600);
    gl.BindFramebuffer(kFbo, out.fboComp);
}

void havenHdrPresent(const HavenHdrPicture &picture, const HavenHdrLook &look, int interval)
{
    // Highlights fade in and out with the 3D scene over about a third of a second (a movie starts, a logo ends).
    const bool world = picture.world && picture.hudTex != 0u;
    out.worldNow = std::clamp(out.worldNow + (world ? 0.05f : -0.05f), 0.0f, 1.0f);

    static const float kStrength[3] = {0.35f, 0.65f, 1.0f};
    const float screenPeak = g_screenPeak.load() >= 250.0f ? g_screenPeak.load() : 600.0f;
    const float peak = look.peak > 0 ? static_cast<float>(look.peak) : screenPeak;
    const float paper = std::min(look.paper > 0 ? static_cast<float>(look.paper) : g_sdrWhite.load(), peak);

    const auto setup = [&](uint prog)
    {
        gl.UseProgram(prog);
        const auto u = [&](const char *n)
        { return gl.GetUniformLocation(prog, n); };
        gl.Uniform1i(u("uPic"), 0);
        gl.Uniform1i(u("uHud"), 1);
        gl.Uniform4f(u("uHudRect"), picture.hudRect[0], picture.hudRect[1], picture.hudRect[2], picture.hudRect[3]);
        gl.Uniform4f(u("uDst"), picture.dst[0], picture.dst[1], picture.dst[2], picture.dst[3]);
        gl.Uniform4f(u("uLook"), paper, peak, kStrength[std::clamp(look.strength, 0, 2)], picture.hudTex ? out.worldNow : 0.0f);
        if (prog == out.progFinal)
        {
            gl.Uniform1i(u("uComp"), 2);
            gl.Uniform1i(u("uArea"), 3);
            gl.Uniform1i(u("uVivid"), look.vivid ? 1 : 0);
        }
    };
    gl.Disable(kBlend);
    gl.Disable(kDepth);
    gl.Disable(kScissor);
    gl.Disable(kCull);
    gl.BindVertexArray(out.vao);
    bindTexture(0, out.texPic);
    bindTexture(1, picture.hudTex);
    bindTexture(2, out.texComp);
    bindTexture(3, out.texArea);

    gl.BindFramebuffer(kFbo, out.fboArea);
    gl.Viewport(0, 0, std::max(1, out.w / 4), std::max(1, out.h / 4));
    setup(out.progArea);
    gl.DrawArrays(4, 0, 3);
    gl.GenerateMipmap(kTex2D); // unit 3 = texArea

    const bool locked = gl.DXLockObjects(out.glDevice, 1, &out.glShared) != 0;
    if (locked)
    {
        gl.BindFramebuffer(kFbo, out.fboShared);
        gl.Viewport(0, 0, out.w, out.h);
        setup(out.progFinal);
        gl.DrawArrays(4, 0, 3);
        static const char *const dump = std::getenv("PS2X_HDR_DUMP");
        static int frame = 0;
        if (dump && ++frame % 60 == 0 && GetFileAttributesA(dump) == INVALID_FILE_ATTRIBUTES)
        {
            std::vector<float> px(static_cast<size_t>(out.w) * out.h * 4u);
            gl.ReadPixels(0, 0, out.w, out.h, kRgba, kFloat, px.data());
            const std::string part = std::string(dump) + ".part";
            if (FILE *f = std::fopen(part.c_str(), "wb"))
            {
                const int size[2] = {out.w, out.h};
                std::fwrite(size, sizeof(int), 2, f);
                std::fwrite(px.data(), sizeof(float), px.size(), f);
                std::fclose(f);
                MoveFileA(part.c_str(), dump);
            }
        }
        gl.DXUnlockObjects(out.glDevice, 1, &out.glShared);
    }
    for (int i = 3; i >= 0; --i)
        bindTexture(static_cast<uint>(i), 0);
    gl.UseProgram(0);
    gl.BindVertexArray(0);
    gl.Enable(kBlend); // raylib keeps blending and face culling on
    gl.Enable(kCull);
    gl.BindFramebuffer(kFbo, 0);
    gl.Viewport(0, 0, out.w, out.h);

    HRESULT shown = E_FAIL;
    ID3D11Texture2D *back = nullptr;
    if (locked && SUCCEEDED(out.chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&back))))
    {
        out.ctx->CopyResource(back, out.shared);
        back->Release();
        shown = out.chain->Present(interval > 0 ? 1u : 0u, 0);
        if (!(GetWindowLongPtrW(out.child, GWL_STYLE) & WS_VISIBLE))
            ShowWindow(out.child, SW_SHOWNA); // only once there is a picture in it
    }
    if (FAILED(shown))
    {
        std::fprintf(stderr, "[haven-hdr] presenting failed (0x%08lx); back to the normal picture\n", static_cast<unsigned long>(shown));
        out.close();
        return;
    }
    // A window nobody can see does not wait for the screen: keep the pace here instead.
    if (shown == DXGI_STATUS_OCCLUDED && interval > 0)
        std::this_thread::sleep_until(std::min(out.lastPresent, std::chrono::steady_clock::now()) + std::chrono::microseconds(16600));
    out.lastPresent = std::chrono::steady_clock::now();
}
#endif
