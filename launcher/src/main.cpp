// Haven launcher: Win32 + DirectX 11 + Dear ImGui.
#include "core.h"
#include "update.h"
#include "steam.h"
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGISwapChain *g_swap;
static ID3D11RenderTargetView *g_rtv;
static HWND g_wnd;
static float g_scale = 1.f;
static UINT g_w, g_h;
static ImFont *g_font, *g_bold;

static Paths P;
static Settings S;
static Setup g_setup;
static Game g_game;
static Updater g_up;
static steam::Adder g_steam;
static bool g_notes = false, g_restart = false;
static const char kVersion[] = HAVEN_VERSION;
static std::wstring g_iso;
static int g_page = 0;
static std::string g_note;      // short message under the settings
static bool g_dirty = false;    // a setting changed and is not saved yet

static const ImU32 GOLD = IM_COL32(226, 168, 76, 255), DIM = IM_COL32(150, 158, 176, 255), RED = IM_COL32(240, 120, 105, 255);

static bool installed()
{
    std::error_code ec;
    return fs::is_regular_file(P.exe(), ec) && fs::is_regular_file(P.elf(), ec);
}

// The installed game was built with another kit than the one here (after an update).
static bool needsBuild()
{
    static DWORD at = 0;
    static bool need = false;
    if (GetTickCount() - at > 1000 || !at)
    {
        at = GetTickCount() | 1;
        std::string a, b;
        need = installed() && jsonField(readAll(P.config()), "kit", a) && jsonField(readAll(P.kit / "kit.json"), "id", b) && a != b;
    }
    return need;
}
static bool autoCheck()
{
    std::string v;
    return !jsonField(readAll(P.config()), "check_updates", v) || v != "false";
}

static void target()
{
    ID3D11Texture2D *t = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&t));
    if (t) { g_dev->CreateRenderTargetView(t, nullptr, &g_rtv); t->Release(); }
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return 1;
    switch (m)
    {
    case WM_SIZE:
        if (w != SIZE_MINIMIZED) { g_w = LOWORD(l); g_h = HIWORD(l); }
        return 0;
    case WM_GETMINMAXINFO:
        reinterpret_cast<MINMAXINFO *>(l)->ptMinTrackSize = {LONG(820 * g_scale), LONG(560 * g_scale)};
        return 0;
    case WM_DPICHANGED:
    {
        const RECT *r = reinterpret_cast<RECT *>(l);
        g_scale = LOWORD(w) / 96.f;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DROPFILES:
    {
        wchar_t f[2048];
        if (DragQueryFileW(HDROP(w), 0, f, 2048) && g_setup.state != Setup::Running) { g_iso = f; g_setup.state = Setup::Idle; }
        DragFinish(HDROP(w));
        return 0;
    }
    case WM_CLOSE:
        if (g_setup.state == Setup::Running &&
            MessageBoxW(h, L"The game is still being installed.\n\nStop it and close? It carries on from here next time.",
                        L"Haven", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
            return 0;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static std::wstring pick(bool folder)
{
    std::wstring out;
    IFileOpenDialog *d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&d)))) return out;
    if (folder)
    {
        DWORD o; d->GetOptions(&o); d->SetOptions(o | FOS_PICKFOLDERS);
        d->SetTitle(L"Choose the saves folder to copy from");
    }
    else
    {
        const COMDLG_FILTERSPEC f[] = {{L"PS2 disc image (*.iso, *.bin)", L"*.iso;*.bin"}, {L"All files", L"*.*"}};
        d->SetFileTypes(2, f);
        d->SetTitle(L"Choose your Haven: Call of the King disc image");
    }
    IShellItem *i = nullptr;
    if (SUCCEEDED(d->Show(g_wnd)) && SUCCEEDED(d->GetResult(&i)))
    {
        PWSTR s = nullptr;
        if (SUCCEEDED(i->GetDisplayName(SIGDN_FILESYSPATH, &s))) { out = s; CoTaskMemFree(s); }
        i->Release();
    }
    d->Release();
    return out;
}

static void openPath(const fs::path &p) { ShellExecuteW(g_wnd, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

// Copies another Haven saves folder in. Never replaces saves that are already here.
static std::string importSaves(const fs::path &from)
{
    std::error_code ec;
    if (!fs::is_directory(from / "mc0", ec)) return "That folder has no Haven saves (no mc0 folder in it).";
    if (fs::equivalent(from, P.saves(), ec)) return "That is already the saves folder of this game.";
    ec.clear();
    if (fs::exists(P.saves() / "mc0", ec) && !fs::is_empty(P.saves() / "mc0", ec))
        return "There are saves here already, so nothing was copied.";
    for (const char *d : {"mc0", "mc1", "exact_spots"})
    {
        ec.clear();
        if (!fs::exists(from / d, ec)) continue;
        fs::create_directories(P.saves(), ec);
        fs::copy(from / d, P.saves() / d, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        if (ec) return "Copying the saves failed: " + ec.message();
    }
    return "Saves copied.";
}

// ---- widgets -----------------------------------------------------------------------------------------------------------
static float px(float v) { return v * g_scale; }

static void text(const char *s, float size, ImU32 col = IM_COL32(236, 238, 244, 255), ImFont *f = nullptr, bool wrap = false)
{
    ImGui::PushFont(f ? f : g_font, size);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    if (wrap) ImGui::TextWrapped("%s", s); else ImGui::TextUnformatted(s);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

static bool bigButton(const char *label, ImVec2 size, bool enabled = true)
{
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(214, 148, 52, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(236, 174, 80, 255));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(190, 126, 36, 255));
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(24, 18, 8, 255));
    ImGui::PushFont(g_bold, 24);
    const bool r = ImGui::Button(label, size);
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    return r;
}

static void row(const char *label, const char *help)
{
    ImGui::TableNextRow(0, px(42));
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (help) { ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0)); text(help, 13, DIM, nullptr, true); ImGui::PopStyleVar(); }
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-px(8));
}

struct Opt { const char *name; float v; };

static void combo(const char *label, const char *key, float def, std::initializer_list<Opt> opts, const char *help = nullptr)
{
    row(label, help);
    const float cur = S.get(key, def);
    char other[32]; std::snprintf(other, sizeof other, "%g", cur);
    const char *shown = other;
    for (auto &o : opts) if (std::fabs(o.v - cur) < 0.001f) shown = o.name;
    ImGui::PushID(key);
    if (ImGui::BeginCombo("##c", shown))
    {
        for (auto &o : opts)
            if (ImGui::Selectable(o.name, shown == o.name))
            {
                S.set(key, o.v);
                g_dirty = true;
                if (!strcmp(key, "resPreset"))
                {
                    static const int W[] = {640, 1280, 1920, 2560, 3840}, H[] = {448, 720, 1080, 1440, 2160};
                    S.set("windowWidth", float(W[int(o.v)])); S.set("windowHeight", float(H[int(o.v)]));
                }
            }
        ImGui::EndCombo();
    }
    ImGui::PopID();
}
static void toggle(const char *label, const char *key, float def, const char *help = nullptr)
{
    row(label, help);
    bool on = S.get(key, def) != 0;
    ImGui::PushID(key);
    if (ImGui::Checkbox(on ? "On" : "Off", &on)) { S.set(key, on ? 1.f : 0.f); g_dirty = true; }
    ImGui::PopID();
}
static void slider(const char *label, const char *key, int def, int lo, int hi, const char *help = nullptr)
{
    row(label, help);
    int v = std::clamp(int(S.get(key, float(def))), lo, hi);
    ImGui::PushID(key);
    if (ImGui::SliderInt("##s", &v, lo, hi, "%d%%", ImGuiSliderFlags_AlwaysClamp)) { S.set(key, float(v)); g_dirty = true; }
    ImGui::PopID();
}
static bool table(const char *id)
{
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_PadOuterX)) return false;
    ImGui::TableSetupColumn("a", ImGuiTableColumnFlags_WidthStretch, 1.25f);
    ImGui::TableSetupColumn("b", ImGuiTableColumnFlags_WidthStretch, 1.f);
    return true;
}

// ---- pages --------------------------------------------------------------------------------------------------------------
static void pageDisplay()
{
    if (!table("disp")) return;
    combo("Window", "displayMode", 0, {{"Window", 0}, {"Borderless full screen", 1}, {"Full screen", 2}});
    combo("Resolution", "resPreset", 0, {{"PS2 640 x 448", 0}, {"720p", 1}, {"1080p", 2}, {"1440p", 3}, {"4K", 4}});
    combo("Picture shape", "aspectRatio", 0, {{"4:3 (original)", 0}, {"16:9", 1}, {"16:10", 2}, {"21:9", 3}, {"32:9", 4}, {"Match the window", 5}, {"Stretch 4:3", 6}});
    toggle("Keep menus and HUD in shape", "hudKeep43", 1, "Off stretches them with the picture.");
    combo("Frame generation", "frameGenMode", 0, {{"Off (60 FPS)", 0}, {"2x (120 FPS)", 1}, {"3x (180 FPS)", 2}, {"4x (240 FPS)", 3}, {"Match the screen", 4}},
          "The game runs at 60. This adds in-between pictures for fast screens.");
    toggle("Show FPS", "showFps", 0);
    ImGui::EndTable();
    ImGui::Dummy(ImVec2(0, px(10)));
    text("HDR", 20, GOLD, g_bold);
    if (!table("hdr")) return;
    toggle("HDR", "hdrMode", 0, "Needs an HDR screen with HDR switched on in Windows (Win + Alt + B).");
    ImGui::BeginDisabled(S.get("hdrMode", 0) == 0);
    combo("Highlights", "hdrHighlights", 1, {{"Low", 0}, {"Normal", 1}, {"High", 2}});
    combo("Brightness", "hdrPaperWhite", 0, {{"Automatic", 0}, {"100 nits", 100}, {"150 nits", 150}, {"200 nits", 200}, {"250 nits", 250}, {"300 nits", 300}, {"400 nits", 400}});
    combo("Peak brightness", "hdrPeak", 0, {{"Automatic", 0}, {"400 nits", 400}, {"600 nits", 600}, {"800 nits", 800}, {"1000 nits", 1000}, {"1500 nits", 1500}, {"2000 nits", 2000}});
    combo("Colours", "hdrVivid", 0, {{"Natural", 0}, {"Vivid", 1}});
    ImGui::EndDisabled();
    ImGui::EndTable();
}

static void pageGraphics()
{
    static const std::initializer_list<Opt> mult = {{"0.5x", .5f}, {"1x (original)", 1}, {"1.5x", 1.5f}, {"2x", 2}, {"3x", 3}, {"5x", 5}, {"8x", 8}, {"10x", 10}};
    if (!table("gfx")) return;
    combo("Render scale", "renderScalePct", 100, {{"50%", 50}, {"75%", 75}, {"100%", 100}, {"125%", 125}, {"150%", 150}, {"200%", 200}},
          "Above 100% is sharper and heavier on the graphics card.");
    combo("Anti-aliasing", "msaaSamples", 1, {{"Off", 1}, {"2x MSAA", 2}, {"4x MSAA", 4}, {"8x MSAA", 8}});
    combo("Texture sharpness at an angle", "anisoLevel", 1, {{"Off", 1}, {"2x", 2}, {"4x", 4}, {"8x", 8}, {"16x", 16}});
    combo("Ray tracing", "rayTracingMode", 0, {{"Off", 0}, {"Low", 1}, {"High", 2}});
    combo("Picture filter", "presentFilter", 1, {{"Sharp", 0}, {"Smooth", 1}});
    ImGui::EndTable();
    ImGui::Dummy(ImVec2(0, px(10)));
    text("View distance", 20, GOLD, g_bold);
    if (!table("dist")) return;
    combo("Far distance", "farClipMultiplier", 1, mult);
    combo("Terrain distance", "terrainChunkRadiusMultiplier", 1, mult);
    combo("Characters and objects", "actorCullMultiplier", 1, mult);
    combo("Detail distance", "lodDistanceMultiplier", 1, mult);
    toggle("Always use full detail", "forceMaxLOD", 0);
    combo("Fog distance", "fogDistanceMultiplier", 1, mult);
    toggle("Turn fog off", "disableFog", 0);
    ImGui::EndTable();
}

static void pageControls()
{
    static const std::initializer_list<Opt> inv = {{"Normal", 0}, {"Invert left / right", 1}, {"Invert up / down", 2}, {"Invert both", 3}};
    if (!table("ctl")) return;
    combo("Button pictures", "promptStyle", 0, {{"Automatic", 0}, {"PlayStation", 1}, {"Xbox", 2}, {"Keyboard", 3}});
    toggle("Rumble", "rumbleEnabled", 1);
    slider("Stick dead zone", "stickDeadzonePct", 15, 5, 35);
    combo("Mouse look", "mouseLookMode", 1, {{"Off", 0}, {"Hold right button", 1}, {"Capture (F4)", 2}});
    combo("Mouse speed", "mouseSensitivity", 1, {{"0.25x", .25f}, {"0.5x", .5f}, {"0.75x", .75f}, {"1x", 1}, {"1.5x", 1.5f}, {"2x", 2}, {"3x", 3}, {"4x", 4}});
    toggle("Invert mouse up / down", "invertMouseY", 0);
    ImGui::EndTable();
    ImGui::Dummy(ImVec2(0, px(10)));
    text("Camera", 20, GOLD, g_bold);
    if (!table("cam")) return;
    slider("Turn speed", "cameraSpeedPct", 100, 35, 100);
    combo("Smooth camera", "smoothCamera", 0, {{"Off", 0}, {"Low", 1}, {"High", 2}, {"Max", 3}});
    combo("On foot", "camInvertOnFoot", 0, inv);
    combo("Vehicles", "camInvertVehicle", 0, inv);
    combo("Flying", "camInvertFlight", 0, inv);
    combo("Aiming and rail", "camInvertAimRail", 0, inv);
    ImGui::EndTable();
    text("Keyboard keys are changed in the game: Options, Game Options, PC Settings.", 14, DIM, nullptr, true);
}

static void pageTools()
{
    const ImVec2 b(px(250), px(38));
    auto item = [&](const char *label, const char *help, bool enabled = true) {
        ImGui::BeginDisabled(!enabled);
        const bool r = ImGui::Button(label, b);
        ImGui::EndDisabled();
        ImGui::SameLine(0, px(16));
        ImGui::AlignTextToFramePadding();
        text(help, 15, DIM, nullptr, true);
        return r;
    };
    text("Folders", 20, GOLD, g_bold);
    if (item("Open game folder", "Where everything is installed.")) openPath(P.root);
    if (item("Open saves folder", "Your saves and settings.")) { std::error_code ec; fs::create_directories(P.saves(), ec); openPath(P.saves()); }
    if (item("Open game log", "Useful when reporting a problem.", fs::exists(P.gameLog()))) openPath(P.gameLog());
    ImGui::Dummy(ImVec2(0, px(8)));
    text("Saves", 20, GOLD, g_bold);
    if (item("Copy saves from...", "Bring saves over from another copy of the game.", !g_game.running()))
    {
        const std::wstring f = pick(true);
        if (!f.empty()) g_note = importSaves(f);
    }
    ImGui::Dummy(ImVec2(0, px(8)));
    text("Steam", 20, GOLD, g_bold);
    {
        const int st = g_steam.state;
        const std::string m = st == steam::Adder::Idle ? "For a Steam Controller: start Haven from Steam and it works like an Xbox controller. Steam closes and opens again for a moment."
                                                       : g_steam.message();
        if (item("Add to Steam", m.c_str(), !g_steam.busy())) g_steam.start(P.root / "HavenLauncher.exe");
    }
    ImGui::Dummy(ImVec2(0, px(8)));
    text("Updates", 20, GOLD, g_bold);
    {
        const int st = g_up.state;
        const std::string now = std::string("You have version ") + kVersion + ". ";
        const std::string m = st == Updater::Checking ? "Looking for a new version..." : st == Updater::UpToDate ? now + "That is the newest."
            : st == Updater::Available ? now + g_up.version + " is available." : st == Updater::Failed ? g_up.message() : now;
        if (item("Check for updates", m.c_str(), !g_up.busy())) g_up.check(P, kVersion, false);
        bool on = autoCheck();
        if (ImGui::Checkbox("Check when the launcher starts", &on)) setConfig(P, "check_updates", on ? "true" : "false");
    }
    ImGui::Dummy(ImVec2(0, px(8)));
    text("Repair", 20, GOLD, g_bold);
    std::error_code ec;
    if (item("Build the game again", "Takes a few minutes. Saves and settings stay.", !g_game.running() && fs::exists(P.packed(), ec)))
        g_setup.start(P, "rebuild", L"");
    if (item("Copy from disc again", "Pick your disc image to replace damaged game files.", !g_game.running()))
    {
        const std::wstring f = pick(false);
        if (!f.empty())
        {
            fs::remove(P.root / "workspace/state.json", ec);   // forget what was already copied
            g_iso = f;
            g_setup.start(P, "install", f);
        }
    }
}

static void progressPage()
{
    static const char *kStage[] = {"Copy the game from your disc", "Convert the game code", "Build the game", "Finish"};
    const int st = g_setup.stage, s = g_setup.state;
    text(g_setup.cmd == "rebuild" ? "Building the game again" : "Installing", 32, IM_COL32(236, 238, 244, 255), g_bold);
    ImGui::Dummy(ImVec2(0, px(12)));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (int i = 1; i <= 4; ++i)
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImVec2 c(p.x + px(12), p.y + px(13));
        if (i < st) dl->AddCircleFilled(c, px(8), GOLD);
        else if (i == st) { dl->AddCircle(c, px(8), s == Setup::Failed ? RED : GOLD, 0, px(2.5f)); dl->AddCircleFilled(c, px(3.5f), s == Setup::Failed ? RED : GOLD); }
        else dl->AddCircle(c, px(8), IM_COL32(80, 88, 108, 255), 0, px(2));
        ImGui::Indent(px(34));
        text(kStage[i - 1], 18, i == st ? IM_COL32(236, 238, 244, 255) : DIM);
        ImGui::Unindent(px(34));
        ImGui::Dummy(ImVec2(0, px(4)));
    }
    ImGui::Dummy(ImVec2(0, px(12)));
    if (s == Setup::Running)
    {
        const float f = std::clamp(g_setup.pct / 100.f, 0.f, 1.f);
        char b[16]; std::snprintf(b, sizeof b, "%d%%", int(f * 100));
        ImGui::ProgressBar(f, ImVec2(-1, px(26)), b);
        text(g_setup.message().c_str(), 16, DIM, nullptr, true);
        ImGui::Dummy(ImVec2(0, px(14)));
        text("You can use your PC while this runs.", 15, DIM);
        ImGui::Dummy(ImVec2(0, px(6)));
        if (ImGui::Button("Stop", ImVec2(px(140), px(40)))) g_setup.cancel();
        return;
    }
    text(g_setup.message().c_str(), 18, s == Setup::Failed ? RED : IM_COL32(236, 238, 244, 255), nullptr, true);
    ImGui::Dummy(ImVec2(0, px(14)));
    if (bigButton("Try again", ImVec2(px(200), px(48)))) g_setup.start(P, g_setup.cmd, g_setup.cmd == "rebuild" ? L"" : g_iso);
    ImGui::SameLine(0, px(12));
    if (ImGui::Button("Back", ImVec2(px(140), px(48)))) g_setup.state = Setup::Idle;
    std::error_code ec;
    if (s == Setup::Failed && fs::exists(P.setupLog(), ec))
    {
        ImGui::SameLine(0, px(12));
        if (ImGui::Button("Open details", ImVec2(px(160), px(48)))) openPath(P.setupLog());
    }
}

static void updateBar()
{
    const int st = g_up.state;
    const bool build = needsBuild();
    if (st != Updater::Available && st != Updater::Downloading && st != Updater::Ready && !(st == Updater::Failed && !g_up.version.empty()) && !build) return;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(40, 47, 70, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(16), px(12)));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(8));
    ImGui::BeginChild("upd", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY);
    if (build)
    {
        text("The update is in. Build the game again to finish it.", 17, GOLD, g_bold, true);
        text("Takes a few minutes. Saves and settings stay.", 14, DIM, nullptr, true);
        ImGui::BeginDisabled(g_game.running());
        if (ImGui::Button("Build now", ImVec2(px(150), px(36)))) g_setup.start(P, "rebuild", L"");
        ImGui::EndDisabled();
    }
    else if (st == Updater::Downloading || st == Updater::Ready)
    {
        text(("Downloading version " + g_up.version).c_str(), 17, GOLD, g_bold);
        const float f = std::clamp(g_up.pct / 100.f, 0.f, 1.f);
        char b[16]; std::snprintf(b, sizeof b, "%d%%", int(f * 100));
        ImGui::ProgressBar(f, ImVec2(-1, px(22)), b);
    }
    else
    {
        char b[96]; std::snprintf(b, sizeof b, "Version %s is available (%.0f MB)", g_up.version.c_str(), std::max(1.0, double(g_up.size) / 1e6));
        text(b, 17, GOLD, g_bold);
        if (st == Updater::Failed) text(g_up.message().c_str(), 15, RED, nullptr, true);
        ImGui::BeginDisabled(g_game.running());
        if (ImGui::Button(st == Updater::Failed ? "Try again" : "Update now", ImVec2(px(150), px(36)))) g_up.download(P);
        ImGui::EndDisabled();
        if (!g_up.notes.empty())
        {
            ImGui::SameLine();
            if (ImGui::Button(g_notes ? "Hide changes" : "What's new", ImVec2(px(150), px(36)))) g_notes = !g_notes;
            if (g_notes)
            {
                ImGui::BeginChild("notes", ImVec2(0, px(150)));
                text(g_up.notes.c_str(), 15, IM_COL32(220, 224, 234, 255), nullptr, true);
                ImGui::EndChild();
            }
        }
        if (g_game.running()) text("Close the game to update.", 14, DIM);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0, px(6)));
}

static void welcomePage()
{
    text("Set up the game", 32, IM_COL32(236, 238, 244, 255), g_bold);
    text("You need your own copy of Haven: Call of the King for PlayStation 2 (US version, SLUS-20517), as a disc image. "
         "No game files come with this program.", 17, DIM, nullptr, true);
    ImGui::Dummy(ImVec2(0, px(14)));
    const ImVec2 p = ImGui::GetCursorScreenPos(), sz(ImGui::GetContentRegionAvail().x, px(170));
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const bool clicked = ImGui::InvisibleButton("drop", sz), hot = ImGui::IsItemHovered();
    dl->AddRectFilled(p, ImVec2(p.x + sz.x, p.y + sz.y), hot ? IM_COL32(44, 52, 74, 255) : IM_COL32(30, 36, 52, 255), px(10));
    dl->AddRect(p, ImVec2(p.x + sz.x, p.y + sz.y), hot || !g_iso.empty() ? GOLD : IM_COL32(80, 90, 116, 255), px(10), 0, px(2));
    const std::string name = g_iso.empty() ? "Drop your disc image here" : narrow(fs::path(g_iso).filename().wstring());
    const char *sub = g_iso.empty() ? "or click to choose the .iso file" : "Click to choose another file";
    auto centre = [&](const char *t, float size, float y, ImU32 col, ImFont *f) {
        const ImVec2 ts = f->CalcTextSizeA(px(size), sz.x - px(30), 0, t);
        dl->PushClipRect(p, ImVec2(p.x + sz.x, p.y + sz.y), true);
        dl->AddText(f, px(size), ImVec2(p.x + std::max(px(15), (sz.x - ts.x) / 2), p.y + px(y)), col, t);
        dl->PopClipRect();
    };
    centre(name.c_str(), 24, 56, IM_COL32(236, 238, 244, 255), g_bold);
    centre(sub, 16, 96, DIM, g_font);
    if (clicked) { const std::wstring f = pick(false); if (!f.empty()) g_iso = f; }
    ImGui::Dummy(ImVec2(0, px(14)));
    if (bigButton("Install", ImVec2(px(220), px(54)), !g_iso.empty())) g_setup.start(P, "install", g_iso);
    ImGui::SameLine(0, px(18));
    ImGui::BeginGroup();
    ULARGE_INTEGER fr{};
    GetDiskFreeSpaceExW(P.root.c_str(), &fr, nullptr, nullptr);
    char b[512];
    std::snprintf(b, sizeof b, "Installs to %s", narrow(P.root.wstring()).c_str());
    text(b, 15, DIM, nullptr, true);
    std::snprintf(b, sizeof b, "Needs about 7 GB, %.0f GB free.", double(fr.QuadPart) / 1e9);
    text(b, 15, fr.QuadPart < 7000000000ull ? RED : DIM);
    ImGui::EndGroup();
}

static void mainPages()
{
    static const char *kTab[] = {"Display", "Graphics", "Controls", "Tools"};
    for (int i = 0; i < 4; ++i)
    {
        if (i) ImGui::SameLine(0, px(6));
        const bool on = g_page == i;
        ImGui::PushStyleColor(ImGuiCol_Button, on ? IM_COL32(58, 68, 96, 255) : IM_COL32(0, 0, 0, 0));
        if (on) ImGui::PushStyleColor(ImGuiCol_Text, GOLD);
        if (ImGui::Button(kTab[i], ImVec2(px(118), px(38)))) { g_page = i; g_note.clear(); }
        ImGui::PopStyleColor(on ? 2 : 1);
    }
    ImGui::Dummy(ImVec2(0, px(4)));
    const bool lock = g_game.running() && g_page < 3;
    if (lock) text("The game is running. Change these in the game's own menu, or close it first.", 15, GOLD, nullptr, true);
    ImGui::BeginChild("page", ImVec2(0, g_note.empty() ? 0 : -px(32)));
    ImGui::BeginDisabled(lock);
    switch (g_page)
    {
    case 0: pageDisplay(); break;
    case 1: pageGraphics(); break;
    case 2: pageControls(); break;
    default: pageTools();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
    if (!g_note.empty()) text(g_note.c_str(), 15, GOLD);
}

static void play()
{
    if (g_dirty) { S.save(); g_dirty = false; }
    g_game.start(P);
}

static void side()
{
    text("HAVEN", 40, GOLD, g_bold);
    text("Call of the King", 19);
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - px(170));
    const bool ready = installed() && g_setup.state != Setup::Running;
    if (!g_game.error.empty()) text(g_game.error.c_str(), 14, RED, nullptr, true);
    if (bigButton(g_game.running() ? "RUNNING" : "PLAY", ImVec2(-1, px(64)), ready && !g_game.running())) play();
    std::string built;
    if (ready && jsonField(readAll(P.config()), "built", built)) built = "Built " + built.substr(0, 10);
    else if (!ready) built = g_setup.state == Setup::Running ? "Installing..." : "Not installed yet";
    text((std::string("Version ") + kVersion + "  -  " + built).c_str(), 14, DIM);
    text("Fan-made PC version. Not linked to the makers of the game.", 12, IM_COL32(110, 118, 138, 255), nullptr, true);
}

static void ui()
{
    const ImGuiViewport *v = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(v->Pos);
    ImGui::SetNextWindowSize(v->Size);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar();
    const float sw = px(250);
    ImGui::GetWindowDrawList()->AddRectFilledMultiColor(v->Pos, ImVec2(v->Pos.x + sw, v->Pos.y + v->Size.y),
        IM_COL32(34, 40, 62, 255), IM_COL32(24, 28, 44, 255), IM_COL32(13, 15, 24, 255), IM_COL32(18, 20, 32, 255));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(22), px(22)));
    ImGui::BeginChild("side", ImVec2(sw, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    side();
    ImGui::EndChild();
    ImGui::SameLine(0, 0);
    ImGui::BeginChild("body", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    const int st = g_setup.state;
    if (st == Setup::Running || st == Setup::Failed || st == Setup::Cancelled) progressPage();
    else
    {
        updateBar();
        if (installed()) mainPages();
        else welcomePage();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::End();
}

static void tick()
{
    if (g_game.poll()) S.load(P.saves());     // the game may have changed its settings
    if (g_setup.state == Setup::Done)
    {
        g_setup.state = Setup::Idle;
        S.load(P.saves());
        if (!S.existed) S.firstRun();
        g_note = "The game is ready. Press PLAY.";
    }
    if (g_up.state == Updater::Ready && g_setup.state != Setup::Running && !g_game.running())
    {
        std::string e;
        if (g_up.apply(P, e)) { g_restart = true; g_up.state = Updater::Idle; }
        else { g_note = e; g_up.state = Updater::Available; }
    }
    if (g_dirty && !ImGui::IsAnyItemActive())
    {
        g_dirty = false;
        g_note = S.save() ? "Saved." : "The settings could not be saved. Is the folder read-only?";
    }
}

static void style()
{
    ImGuiStyle s;
    ImGui::StyleColorsDark(&s);
    s.WindowBorderSize = 0; s.ChildBorderSize = 0; s.FrameRounding = 6; s.PopupRounding = 6; s.GrabRounding = 5; s.ScrollbarRounding = 6;
    s.FramePadding = ImVec2(12, 8); s.ItemSpacing = ImVec2(10, 8); s.CellPadding = ImVec2(6, 7); s.ScrollbarSize = 12;
    auto c = [&](int i, ImU32 v) { s.Colors[i] = ImGui::ColorConvertU32ToFloat4(v); };
    c(ImGuiCol_WindowBg, IM_COL32(18, 21, 32, 255)); c(ImGuiCol_PopupBg, IM_COL32(28, 33, 48, 250));
    c(ImGuiCol_FrameBg, IM_COL32(38, 45, 66, 255)); c(ImGuiCol_FrameBgHovered, IM_COL32(50, 59, 84, 255)); c(ImGuiCol_FrameBgActive, IM_COL32(58, 68, 96, 255));
    c(ImGuiCol_Button, IM_COL32(46, 54, 78, 255)); c(ImGuiCol_ButtonHovered, IM_COL32(64, 75, 106, 255)); c(ImGuiCol_ButtonActive, IM_COL32(54, 63, 90, 255));
    c(ImGuiCol_Header, IM_COL32(64, 75, 106, 255)); c(ImGuiCol_HeaderHovered, IM_COL32(74, 86, 120, 255)); c(ImGuiCol_HeaderActive, IM_COL32(64, 75, 106, 255));
    c(ImGuiCol_CheckMark, GOLD); c(ImGuiCol_SliderGrab, GOLD); c(ImGuiCol_SliderGrabActive, GOLD); c(ImGuiCol_PlotHistogram, IM_COL32(190, 132, 48, 255));
    c(ImGuiCol_TableBorderLight, IM_COL32(40, 47, 68, 255)); c(ImGuiCol_NavCursor, GOLD);
    s.FontSizeBase = 17;
    s.ScaleAllSizes(g_scale);
    s.FontScaleDpi = g_scale;
    ImGui::GetStyle() = s;
}

static void frame()
{
    static float styled = 0;
    if (styled != g_scale) { style(); styled = g_scale; }
    D3D11_TEXTURE2D_DESC d{};
    if (g_rtv)
    {
        ID3D11Resource *r; g_rtv->GetResource(&r); static_cast<ID3D11Texture2D *>(r)->GetDesc(&d); r->Release();
    }
    if (g_w && g_h && (d.Width != g_w || d.Height != g_h))
    {
        if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
        g_swap->ResizeBuffers(0, g_w, g_h, DXGI_FORMAT_UNKNOWN, 0);
        target();
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    tick();
    ui();
    ImGui::Render();
    const float clear[4] = {.07f, .08f, .125f, 1};
    g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_ctx->ClearRenderTargetView(g_rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

// Testing: writes what the window shows to a BMP, also when the window is hidden.
static bool shot(const std::wstring &file)
{
    ID3D11Texture2D *bb = nullptr, *cp = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&bb));
    D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    g_dev->CreateTexture2D(&d, nullptr, &cp);
    g_ctx->CopyResource(cp, bb);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = SUCCEEDED(g_ctx->Map(cp, 0, D3D11_MAP_READ, 0, &m));
    if (ok)
    {
        BITMAPFILEHEADER fh{0x4D42, DWORD(54 + d.Width * d.Height * 4), 0, 0, 54};
        BITMAPINFOHEADER ih{40, LONG(d.Width), -LONG(d.Height), 1, 32, 0, 0, 0, 0, 0, 0};
        std::ofstream o{fs::path(file), std::ios::binary};
        o.write((char *)&fh, 14); o.write((char *)&ih, 40);
        for (UINT y = 0; y < d.Height; ++y)
        {
            std::vector<uint32_t> l((uint32_t *)((char *)m.pData + y * m.RowPitch), (uint32_t *)((char *)m.pData + y * m.RowPitch) + d.Width);
            for (auto &c : l) c = (c & 0xff00ff00u) | ((c & 0xff) << 16) | ((c >> 16) & 0xff);
            o.write((char *)l.data(), d.Width * 4);
        }
        ok = bool(o);
        g_ctx->Unmap(cp, 0);
    }
    cp->Release(); bb->Release();
    return ok;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t me[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, me, MAX_PATH * 4);
    P.root = fs::path(me).parent_path();
    P.kit = P.root / "kit";

    // Test switches: --root DIR --kit DIR --hidden --scale F --size W H --steps "page:1 wait:60 click:X,Y shot:file iso:file ..."
    int argc = 0;
    PWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool hidden = false, updated = false, playNow = false;
    float forceScale = 0;
    int cw = 1060, ch = 700;
    std::vector<std::string> steps;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring a = argv[i];
        if (a == L"--root" && i + 1 < argc) P.root = fs::absolute(argv[++i]);
        else if (a == L"--kit" && i + 1 < argc) P.kit = fs::absolute(argv[++i]);
        else if (a == L"--hidden") hidden = true;
        else if (a == L"--play") playNow = true;   // from Steam: straight into the game
        else if (a == L"--steam-file" && i + 1 < argc) g_steam.testFile = fs::absolute(argv[++i]);
        else if (a == L"--updated" && i + 1 < argc)   // started by the old launcher: let it close first
        {
            updated = true;
            if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, DWORD(_wtoi(argv[++i])))) { WaitForSingleObject(h, 15000); CloseHandle(h); }
        }
        else if (a == L"--update-url" && i + 1 < argc) g_up.testUrl = narrow(argv[++i]);
        else if (a == L"--scale" && i + 1 < argc) forceScale = float(_wtof(argv[++i]));
        else if (a == L"--size" && i + 2 < argc) { cw = _wtoi(argv[++i]); ch = _wtoi(argv[++i]); }
        else if (a == L"--steps" && i + 1 < argc)
        {
            std::istringstream s(narrow(argv[++i])); std::string t;
            while (std::getline(s, t, '|')) steps.push_back(t);
        }
    }
    LocalFree(argv);
    if (!hidden)
    {
        CreateMutexW(nullptr, FALSE, L"HavenPCLauncher");
        if (GetLastError() == ERROR_ALREADY_EXISTS)
        {
            if (HWND o = FindWindowW(L"HavenLauncher", nullptr)) { ShowWindow(o, SW_RESTORE); SetForegroundWindow(o); return 0; }
        }
    }
    Updater::recover(P);
    S.load(P.saves());
    // Started by Steam with --play: run the game and wait for it, so Steam sees it running (and keeps Steam Input on).
    // When it can't start (not installed, needs a build), the launcher opens as usual instead.
    if (playNow && installed() && !needsBuild() && g_game.start(P))
    {
        WaitForSingleObject(g_game.child.process, INFINITE);
        g_game.poll();
        if (g_game.error.empty()) return 0;
    }
    if (updated && needsBuild()) g_setup.start(P, "rebuild", L"");
    if (autoCheck() && !updated && (!hidden || !g_up.testUrl.empty())) g_up.check(P, kVersion, true);

    WNDCLASSEXW wc{sizeof wc, CS_CLASSDC, proc, 0, 0, inst, LoadIconW(inst, L"APPICON"), LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"HavenLauncher", nullptr};
    RegisterClassExW(&wc);
    g_wnd = CreateWindowW(wc.lpszClassName, L"Haven: Call of the King", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 400, 300, nullptr, nullptr, inst, nullptr);
    g_scale = forceScale > 0 ? forceScale : GetDpiForWindow(g_wnd) / 96.f;
    {
        MONITORINFO mi{}; mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        const RECT a = mi.rcWork;
        const int W = std::min<int>(int(cw * g_scale), a.right - a.left), H = std::min<int>(int(ch * g_scale), a.bottom - a.top);
        SetWindowPos(g_wnd, nullptr, (a.left + a.right - W) / 2, (a.top + a.bottom - H) / 2, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    DragAcceptFiles(g_wnd, TRUE);

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_wnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    HRESULT hr = E_FAIL;
    for (D3D_DRIVER_TYPE t : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
        if (SUCCEEDED(hr = D3D11CreateDeviceAndSwapChain(nullptr, t, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, nullptr, &g_ctx))) break;
    if (FAILED(hr))
    {
        MessageBoxW(nullptr, L"DirectX 11 could not be started. Update your graphics driver.", L"Haven", MB_ICONERROR);
        return 1;
    }
    target();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    wchar_t win[MAX_PATH]; GetWindowsDirectoryW(win, MAX_PATH);
    const auto font = [&](const char *f) -> ImFont * {
        const fs::path p = fs::path(win) / "Fonts" / f;
        std::error_code ec;
        return fs::exists(p, ec) ? io.Fonts->AddFontFromFileTTF(p.string().c_str()) : io.Fonts->AddFontDefault();
    };
    g_font = font("segoeui.ttf");
    g_bold = font("seguisb.ttf");
    ImGui_ImplWin32_Init(g_wnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    if (!hidden) ShowWindow(g_wnd, SW_SHOWDEFAULT);

    size_t step = 0;
    int wait = 0, rc = 0;
    for (bool quit = false; !quit;)
    {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&m);
            DispatchMessageW(&m);
            quit |= m.message == WM_QUIT;
        }
        if (quit) break;
        if (IsIconic(g_wnd)) { Sleep(50); if (g_game.poll()) S.load(P.saves()); continue; }
        if (!steps.empty())   // scripted test
        {
            if (wait > 0) --wait;
            else if (step < steps.size())
            {
                const std::string s = steps[step++];
                const size_t c = s.find(':');
                const std::string k = s.substr(0, c), v = c == std::string::npos ? "" : s.substr(c + 1);
                int x = 0, y = 0;
                if (k == "page") g_page = std::atoi(v.c_str());
                else if (k == "wait") wait = std::atoi(v.c_str());
                else if (k == "iso") g_iso = widen(v);
                else if (k == "move" && sscanf(v.c_str(), "%d,%d", &x, &y) == 2) { io.AddMousePosEvent(x * g_scale, y * g_scale); wait = 2; }
                else if (k == "down") { io.AddMouseButtonEvent(0, true); wait = 2; }
                else if (k == "up") { io.AddMouseButtonEvent(0, false); wait = 3; }
                else if (k == "wheel") { io.AddMouseWheelEvent(0, float(std::atof(v.c_str()))); wait = 30; }
                else if (k == "import") g_note = importSaves(widen(v));
                else if (k == "setup") { if (g_setup.state == Setup::Running) { --step; wait = 10; } }   // until it is finished
                else if (k == "update") { if (g_up.busy()) { --step; wait = 5; } }
                else if (k == "killgame") { if (g_game.child.process) TerminateProcess(g_game.child.process, 0); wait = 20; }
                else if (k == "shot") { if (!shot(widen(v))) rc = 2; }
            }
            else break;
        }
        frame();
        g_swap->Present(1, 0);
        if (g_restart) break;
        if (hidden) Sleep(8);
        else if (GetForegroundWindow() != g_wnd) Sleep(60);   // easy on the PC while the game or a build runs
    }
    if (g_dirty) S.save();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_restart)
    {
        std::wstring cmd = L"\"" + (P.root / "HavenLauncher.exe").wstring() + L"\" --updated " + std::to_wstring(GetCurrentProcessId());
        if (hidden) return 10;   // the test starts the new one itself
        STARTUPINFOW si{}; si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, P.root.c_str(), &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    }
    return rc;
}
