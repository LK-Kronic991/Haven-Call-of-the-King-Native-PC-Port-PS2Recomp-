// "Add to Steam": puts Haven into Steam's library as a non-Steam game. Started from Steam, Steam Input turns a Steam
// Controller (or any controller Steam knows) into an Xbox pad for the game, which it already supports.
// Steam keeps its shortcuts in userdata/<account>/config/shortcuts.vdf (binary KeyValues) and writes the file again when it
// closes, so the file is only changed while Steam is closed.
#pragma once
#include "core.h"
#include <shellapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstring>
#include <memory>

namespace steam
{
// Binary KeyValues: 0x00 map, 0x01 string, 0x02 int32, 0x07 uint64, 0x08 end of map. Anything else is not understood.
struct Node
{
    uint8_t type = 0;
    std::string key, str;
    uint64_t num = 0;
    std::vector<Node> kids;
    Node *find(const std::string &k)
    {
        for (auto &n : kids) if (_stricmp(n.key.c_str(), k.c_str()) == 0) return &n;
        return nullptr;
    }
};

inline bool parseMap(const std::string &d, size_t &at, Node &into, int depth)
{
    if (depth > 16) return false;
    auto cstr = [&](std::string &out) {
        const size_t e = d.find('\0', at);
        if (e == std::string::npos) return false;
        out = d.substr(at, e - at);
        at = e + 1;
        return true;
    };
    while (at < d.size())
    {
        Node n;
        n.type = uint8_t(d[at++]);
        if (n.type == 0x08) return true;
        if (!cstr(n.key)) return false;
        if (n.type == 0x00) { if (!parseMap(d, at, n, depth + 1)) return false; }
        else if (n.type == 0x01) { if (!cstr(n.str)) return false; }
        else if (n.type == 0x02 || n.type == 0x07)
        {
            const size_t w = n.type == 0x02 ? 4 : 8;
            if (at + w > d.size()) return false;
            std::memcpy(&n.num, d.data() + at, w);
            at += w;
        }
        else return false;
        into.kids.push_back(std::move(n));
    }
    return false;   // no end marker
}

inline void writeMap(const Node &m, std::string &out)
{
    for (auto &n : m.kids)
    {
        out += char(n.type);
        out += n.key;
        out += '\0';
        if (n.type == 0x00) writeMap(n, out);
        else if (n.type == 0x01) { out += n.str; out += '\0'; }
        else out.append(reinterpret_cast<const char *>(&n.num), n.type == 0x02 ? 4 : 8);
    }
    out += char(0x08);
}

inline Node str(const char *k, const std::string &v) { Node n; n.type = 0x01; n.key = k; n.str = v; return n; }
inline Node num(const char *k, uint32_t v) { Node n; n.type = 0x02; n.key = k; n.num = v; return n; }

inline uint32_t crc32(const std::string &s)
{
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : s)
    {
        c ^= b;
        for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

inline std::string lower(std::string s) { for (auto &c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
inline std::string unquote(std::string s) { s.erase(std::remove(s.begin(), s.end(), '"'), s.end()); return lower(s); }

enum class Result { Added, AlreadyThere, Failed };

// Adds the shortcut to one shortcuts.vdf (made if missing). Keeps a copy of the old file as shortcuts.vdf.bak.
inline Result addTo(const fs::path &vdf, const fs::path &launcher, std::string &error)
{
    std::error_code ec;
    const std::string exe = "\"" + narrow(launcher.wstring()) + "\"";
    Node root;
    if (fs::exists(vdf, ec))
    {
        const std::string d = readAll(vdf);
        size_t at = 0;
        if (!d.empty() && (!parseMap(d, at, root, 0) || at != d.size()))
        {
            error = "Steam's list of non-Steam games could not be read, so it was left alone.";
            return Result::Failed;
        }
    }
    if (!root.find("shortcuts")) { Node s; s.key = "shortcuts"; root.kids.push_back(s); }
    Node &list = *root.find("shortcuts");
    if (list.type != 0x00) { error = "Steam's list of non-Steam games looks different than expected, so it was left alone."; return Result::Failed; }
    int next = 0;
    for (auto &n : list.kids)
    {
        if (n.type != 0x00) continue;
        next = std::max(next, std::atoi(n.key.c_str()) + 1);
        for (const char *k : {"Exe", "exe"})
            if (Node *e = n.find(k); e && e->type == 0x01 && unquote(e->str) == unquote(exe)) return Result::AlreadyThere;
    }
    const std::string name = "Haven: Call of the King";
    Node e;
    e.key = std::to_string(next);
    e.kids = {num("appid", crc32(exe + name) | 0x80000000u), str("AppName", name), str("Exe", exe),
              str("StartDir", "\"" + narrow(launcher.parent_path().wstring()) + "\""), str("icon", narrow(launcher.wstring())),
              str("ShortcutPath", ""), str("LaunchOptions", "--play"), num("IsHidden", 0), num("AllowDesktopConfig", 1),
              num("AllowOverlay", 1), num("OpenVR", 0), num("Devkit", 0), str("DevkitGameID", ""), num("DevkitOverrideAppID", 0),
              num("LastPlayTime", 0), str("FlatpakAppID", "")};
    Node tags; tags.key = "tags";
    e.kids.push_back(tags);
    list.kids.push_back(e);
    std::string out;
    writeMap(root, out);
    fs::create_directories(vdf.parent_path(), ec);
    if (fs::exists(vdf, ec)) fs::copy_file(vdf, fs::path(vdf) += ".bak", fs::copy_options::overwrite_existing, ec);
    const fs::path tmp = fs::path(vdf) += ".tmp";
    if (!writeAll(tmp, out) || (fs::rename(tmp, vdf, ec), ec))
    {
        error = "Steam's list of non-Steam games could not be written.";
        return Result::Failed;
    }
    return Result::Added;
}

inline fs::path folder()
{
    wchar_t b[MAX_PATH]; DWORD n = sizeof b;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, b, &n) != ERROR_SUCCESS) return {};
    fs::path p = fs::path(b).make_preferred();
    std::error_code ec;
    return fs::exists(p / "steam.exe", ec) ? p : fs::path();
}

inline DWORD runningPid()
{
    DWORD pid = 0;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{}; e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(s, &e); ok && !pid; ok = Process32NextW(s, &e))
        if (_wcsicmp(e.szExeFile, L"steam.exe") == 0) pid = e.th32ProcessID;
    CloseHandle(s);
    return pid;
}

// The account that last used Steam: the user folder whose localconfig.vdf changed last.
inline std::vector<fs::path> accounts(const fs::path &steam)
{
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    std::error_code ec;
    for (auto &d : fs::directory_iterator(steam / "userdata", ec))
    {
        const std::wstring n = d.path().filename().wstring();
        if (!d.is_directory(ec) || n == L"0" || n.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
        const fs::path c = d.path() / "config/localconfig.vdf";
        found.push_back({fs::exists(c, ec) ? fs::last_write_time(c, ec) : fs::file_time_type::min(), d.path()});
    }
    std::sort(found.begin(), found.end(), [](auto &a, auto &b) { return a.first > b.first; });
    std::vector<fs::path> out;
    for (auto &f : found) out.push_back(f.second);
    return out;
}

// Runs on its own thread: closes Steam if it is open, adds the shortcut, starts Steam again if it was open.
class Adder
{
public:
    enum State { Idle, Working, Done, Failed };
    std::atomic<int> state{Idle};
    fs::path testFile;   // tests only: write here instead of Steam's own file
    std::string message() { std::lock_guard l(m); return msg; }
    bool busy() const { return state == Working; }
    ~Adder() { if (t.joinable()) t.join(); }

    void start(const fs::path &launcher)
    {
        if (busy()) return;
        if (t.joinable()) t.join();
        state = Working;
        say("Adding Haven to Steam...");
        t = std::thread([=, this] { state = run(launcher) ? Done : Failed; });
    }

private:
    std::thread t;
    std::mutex m;
    std::string msg;
    void say(const std::string &s) { std::lock_guard l(m); msg = s; }

    bool run(const fs::path &launcher)
    {
        std::string e;
        if (!testFile.empty())
        {
            const Result r = addTo(testFile, launcher, e);
            say(r == Result::Added ? "Added." : r == Result::AlreadyThere ? "Already there." : e);
            return r != Result::Failed;
        }
        const fs::path s = folder();
        if (s.empty()) { say("Steam was not found on this PC."); return false; }
        const auto users = accounts(s);
        if (users.empty()) { say("Sign in to Steam once, then try again."); return false; }
        const DWORD pid = runningPid();
        if (pid)
        {
            say("Closing Steam for a moment...");
            HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
            ShellExecuteW(nullptr, nullptr, (s / "steam.exe").c_str(), L"-shutdown", s.c_str(), SW_SHOWNORMAL);
            const bool closed = h && WaitForSingleObject(h, 60000) == WAIT_OBJECT_0;
            if (h) CloseHandle(h);
            if (!closed && runningPid()) { say("Steam did not close. Close Steam yourself, then try again."); return false; }
            Sleep(1500);   // let it finish writing its files
        }
        const Result r = addTo(users.front() / "config/shortcuts.vdf", launcher, e);
        if (pid) ShellExecuteW(nullptr, nullptr, (s / "steam.exe").c_str(), nullptr, s.c_str(), SW_SHOWNORMAL);
        if (r == Result::Failed) { say(e); return false; }
        say(std::string(r == Result::Added ? "Added to Steam" : "Haven is already in Steam") +
            ". Start it from your Steam library to use a Steam Controller.");
        return true;
    }
};
}
