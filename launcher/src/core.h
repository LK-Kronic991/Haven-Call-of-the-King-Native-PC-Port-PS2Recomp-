// Haven launcher: everything that is not drawing (paths, settings file, starting the installer and the game).
#pragma once
#include <windows.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

inline std::wstring widen(const std::string &s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}
inline std::string narrow(const std::wstring &w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
inline std::string readAll(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
}
// Written next to the target and then swapped in, so a crash or full disk never leaves half a file.
inline bool writeAll(const fs::path &p, const std::string &s)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p; tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << s;
        out.flush();
        if (!out) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

// One field of a flat JSON object: "text", number or true/false. Enough for the files used here.
inline bool jsonField(const std::string &j, const std::string &key, std::string &out)
{
    size_t p = j.find("\"" + key + "\"");
    if (p == std::string::npos || (p = j.find(':', p + key.size() + 2)) == std::string::npos) return false;
    p = j.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos) return false;
    out.clear();
    if (j[p] != '"')
    {
        out = j.substr(p, j.find_first_of(",}\r\n", p) - p);
        return true;
    }
    for (++p; p < j.size() && j[p] != '"'; ++p)
    {
        if (j[p] != '\\' || p + 1 >= j.size()) { out += j[p]; continue; }
        const char c = j[++p];
        if (c == 'n') out += '\n';
        else if (c == 't') out += '\t';
        else if (c == 'u' && p + 4 < j.size())
        {
            const wchar_t w = wchar_t(std::strtoul(j.substr(p + 1, 4).c_str(), nullptr, 16));
            out += narrow(std::wstring(1, w));
            p += 4;
        }
        else out += c;
    }
    return true;
}

struct Paths
{
    fs::path root, kit;
    fs::path exe() const { return root / "bin/HavenPC.exe"; }
    fs::path elf() const { return root / "game_data/SLUS_205.17"; }
    fs::path packed() const { return root / "game_data/SLUS_205.17.packed"; }
    fs::path saves() const { return root / "saves"; }
    fs::path config() const { return root / "launcher_config.json"; }
    fs::path setupLog() const { return root / "workspace/setup.log"; }
    fs::path gameLog() const { return root / "logs/game.log"; }
};

// ---- the game's settings (saves/pc_settings.ini; the game also reads saves/settings.json on top of it) ----------------
class Settings
{
public:
    std::vector<std::pair<std::string, std::string>> rows;
    fs::path dir;
    bool existed = false;

    void load(const fs::path &saves)
    {
        dir = saves;
        rows.clear();
        std::istringstream in(readAll(saves / "pc_settings.ini"));
        std::string l;
        while (std::getline(in, l))
        {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            const size_t e = l.find('=');
            if (e != std::string::npos && l[0] != '#') rows.emplace_back(l.substr(0, e), l.substr(e + 1));
        }
        existed = !rows.empty();
        // settings.json wins in the game for the keys it has, so show its values.
        static const char *const kJson[] = {"frameGenMode", "rayTracingMode", "farClipMultiplier", "terrainChunkRadiusMultiplier",
            "actorCullMultiplier", "lodDistanceMultiplier", "fogDistanceMultiplier", "forceMaxLOD", "disableFog", "promptStyle",
            "mouseLookMode", "mouseSensitivity", "invertMouseY", "camInvertOnFoot", "camInvertVehicle", "camInvertFlight",
            "camInvertAimRail", "smoothCamera", "cameraSpeedPct", "stickDeadzonePct", "rumbleEnabled"};
        const std::string j = readAll(saves / "settings.json");
        for (const char *k : kJson)
        {
            std::string v;
            if (jsonField(j, k, v)) set(k, v == "true" ? "1" : v == "false" ? "0" : v);
        }
    }
    const std::string *find(const std::string &k) const
    {
        for (auto &r : rows) if (r.first == k) return &r.second;
        return nullptr;
    }
    float get(const std::string &k, float def) const
    {
        const std::string *v = find(k);
        return v ? std::strtof(v->c_str(), nullptr) : def;
    }
    void set(const std::string &k, const std::string &v)
    {
        for (auto &r : rows) if (r.first == k) { r.second = v; return; }
        rows.emplace_back(k, v);
    }
    void set(const std::string &k, float v)
    {
        char b[32]; std::snprintf(b, sizeof b, "%g", v);
        set(k, std::string(b));
    }
    bool save()
    {
        // aspectMode is the old name of aspectRatio; keep both right, as the game does.
        if (find("aspectRatio"))
        {
            const int a = int(get("aspectRatio", 0));
            set("aspectMode", float(a == 0 ? 0 : a == 6 ? 2 : 1));
        }
        std::string t = "# Haven: Call of the King PC Settings\n";
        for (auto &r : rows) t += r.first + "=" + r.second + "\n";
        if (!writeAll(dir / "pc_settings.ini", t)) return false;
        const std::string old = readAll(dir / "settings.json");
        std::string j = old;
        for (auto &r : rows)
        {
            const size_t k = j.find("\"" + r.first + "\"");
            if (k == std::string::npos) continue;
            size_t a = j.find(':', k);
            if (a == std::string::npos) continue;
            a = j.find_first_not_of(" \t", a + 1);
            const size_t b = j.find_first_of(",}\r\n", a);
            if (a == std::string::npos || b == std::string::npos) continue;
            const bool isBool = j[a] == 't' || j[a] == 'f';
            const std::string v = r.first == "aspectMode" && find("aspectRatio") ? *find("aspectRatio") : r.second;
            j.replace(a, b - a, isBool ? (std::atoi(v.c_str()) ? "true" : "false") : v);
        }
        existed = true;
        return j == old || writeAll(dir / "settings.json", j);
    }
    // First install: a good starting point for this screen instead of the PS2's 640x448 window.
    void firstRun()
    {
        const int h = GetSystemMetrics(SM_CYSCREEN);
        const int p = h >= 2000 ? 4 : h >= 1400 ? 3 : h >= 1000 ? 2 : 1;
        static const int W[] = {640, 1280, 1920, 2560, 3840}, H[] = {448, 720, 1080, 1440, 2160};
        set("displayMode", 1.f); set("resPreset", float(p));
        set("windowWidth", float(W[p])); set("windowHeight", float(H[p]));
        set("renderScalePct", 100.f); set("aspectRatio", 1.f); set("hudKeep43", 1.f);
        set("presentFilter", 1.f); set("msaaSamples", 4.f); set("anisoLevel", 16.f);
        save();
    }
};

// ---- child processes -------------------------------------------------------------------------------------------------
struct Child
{
    HANDLE process = nullptr, job = nullptr, out = nullptr;
    void close()
    {
        for (HANDLE *h : {&process, &job, &out}) if (*h) { CloseHandle(*h); *h = nullptr; }
    }
};

inline std::vector<wchar_t> environmentWith(const std::vector<std::pair<std::wstring, std::wstring>> &extra)
{
    std::vector<wchar_t> b;
    wchar_t *e = GetEnvironmentStringsW();
    for (const wchar_t *p = e; *p; p += wcslen(p) + 1)
    {
        bool replaced = false;
        for (auto &x : extra)
            replaced |= _wcsnicmp(p, (x.first + L"=").c_str(), x.first.size() + 1) == 0;
        if (!replaced) b.insert(b.end(), p, p + wcslen(p) + 1);
    }
    FreeEnvironmentStringsW(e);
    for (auto &x : extra)
    {
        const std::wstring s = x.first + L"=" + x.second;
        b.insert(b.end(), s.c_str(), s.c_str() + s.size() + 1);
    }
    b.push_back(0);
    return b;
}

// log given: output goes to that file. Otherwise it comes back through c.out, and the process ends with the launcher.
inline bool startProcess(const fs::path &exe, const std::vector<std::wstring> &args, const fs::path &cwd,
                         const std::vector<std::pair<std::wstring, std::wstring>> &env, const fs::path *log, Child &c, DWORD &err)
{
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    for (auto &a : args) cmd += L" \"" + a + L"\"";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE w = nullptr;
    if (log)
    {
        std::error_code ec; fs::create_directories(log->parent_path(), ec);
        w = CreateFileW(log->c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
        if (w == INVALID_HANDLE_VALUE) w = nullptr;
    }
    else
    {
        if (!CreatePipe(&c.out, &w, &sa, 0)) { err = GetLastError(); return false; }
        SetHandleInformation(c.out, HANDLE_FLAG_INHERIT, 0);
        c.job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(c.job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    STARTUPINFOW si{}; si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = w;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> block = environmentWith(env);
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, block.data(), cwd.c_str(), &si, &pi);
    err = ok ? 0 : GetLastError();
    if (w) CloseHandle(w);
    if (!ok) { c.close(); return false; }
    if (c.job) AssignProcessToJobObject(c.job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    c.process = pi.hProcess;
    return true;
}

// Runs kit/haven/haven_setup.py and follows what it reports.
class Setup
{
public:
    enum State { Idle, Running, Done, Failed, Cancelled };
    std::atomic<int> state{Idle}, stage{1};
    std::atomic<float> pct{0};
    std::string cmd;

    ~Setup() { cancel(); if (reader.joinable()) reader.join(); }
    std::string message() { std::lock_guard l(m); return msg; }

    void start(const Paths &p, const std::string &command, const std::wstring &iso)
    {
        if (state == Running) return;
        if (reader.joinable()) reader.join();
        child.close();
        cmd = command; stage = 1; pct = 0; cancelled = false;
        say("Starting...");
        std::vector<std::wstring> a{L"-u", (p.kit / "haven/haven_setup.py").wstring(), widen(command)};
        if (!iso.empty()) a.push_back(iso);
        a.push_back(L"--json");
        if (command != "check") { a.push_back(L"--to"); a.push_back(p.root.wstring()); }
        DWORD err = 0;
        state = Running;
        if (!startProcess(p.kit / "toolchain/bin/python.exe", a, p.root, {}, nullptr, child, err))
        {
            say("The installer files are missing or blocked (code " + std::to_string(err) + "). Unpack the download again.");
            state = Failed;
            return;
        }
        reader = std::thread([this] { follow(); });
    }
    void cancel()
    {
        if (state != Running) return;
        cancelled = true;
        if (child.job) TerminateJobObject(child.job, 2);
    }

private:
    Child child;
    std::thread reader;
    std::mutex m;
    std::string msg;
    std::atomic<bool> cancelled{false};

    void say(const std::string &s) { std::lock_guard l(m); msg = s; }
    void follow()
    {
        std::string buf, v, error, last;
        char b[4096];
        DWORD n;
        while (ReadFile(child.out, b, sizeof b, &n, nullptr) && n)
        {
            buf.append(b, n);
            for (size_t e; (e = buf.find('\n')) != std::string::npos; buf.erase(0, e + 1))
            {
                const std::string l = buf.substr(0, e);
                if (jsonField(l, "error", v)) error = v;
                else if (jsonField(l, "msg", v))
                {
                    say(v);
                    if (jsonField(l, "stage", v)) stage = std::atoi(v.c_str());
                    if (jsonField(l, "pct", v)) pct = std::strtof(v.c_str(), nullptr);
                }
                else if (l.size() > 2 && l[0] != '{') last = l;   // a Python error nobody expected
            }
        }
        WaitForSingleObject(child.process, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(child.process, &code);
        if (cancelled) { say("Stopped. Start again to carry on from here."); state = Cancelled; }
        else if (code == 0) state = Done;
        else { say(!error.empty() ? error : "The installer stopped (code " + std::to_string(code) + "). " + last); state = Failed; }
    }
};

struct Game
{
    Child child;
    std::string error;
    bool running() const { return child.process != nullptr; }

    bool start(const Paths &p)
    {
        DWORD err = 0;
        const fs::path log = p.gameLog();
        error.clear();
        // Settings live in <current folder>/saves, so the game runs in the main folder.
        if (startProcess(p.exe(), {p.elf().wstring()}, p.root,
                         {{L"PS2X_SAVE_DIR", p.saves().wstring()}, {L"PS2X_GS_GPU", L"1"}}, &log, child, err))
            return true;
        error = "Windows could not start the game (code " + std::to_string(err) + ").";
        return false;
    }
    // True once, when the game has just closed.
    bool poll()
    {
        if (!child.process || WaitForSingleObject(child.process, 0) != WAIT_OBJECT_0) return false;
        DWORD code = 0;
        GetExitCodeProcess(child.process, &code);
        child.close();
        if (code >= 0x80000000u)
        {
            char b[96]; std::snprintf(b, sizeof b, "The game closed by itself (code %08lX).", code);
            error = b;
        }
        return true;
    }
};
