// Updates from the project's GitHub releases. Each release has release.json, which names two zips with size and SHA-256:
// "patch" (launcher, installer, runtime) and "full" (the same plus the toolchain, for when that changed).
#pragma once
#include "core.h"
#include <winhttp.h>
#include <bcrypt.h>
#include <functional>
#include <map>

#define HAVEN_REPO "LK-Kronic991/Haven-Call-of-the-King-Native-PC-Port-PS2Recomp-"

// {a,b,c} of "v1.2.3"; anything else is {-1}.
inline std::vector<int> versionOf(const std::string &s)
{
    int a, b, c; char rest;
    const char *p = s.c_str() + (!s.empty() && (s[0] == 'v' || s[0] == 'V'));
    if (std::sscanf(p, "%d.%d.%d%c", &a, &b, &c, &rest) != 3 || a < 0 || b < 0 || c < 0) return {-1};
    return {a, b, c};
}

// Sets one field of launcher_config.json and keeps the rest.
inline bool setConfig(const Paths &p, const std::string &key, const std::string &value)
{
    std::string j = readAll(p.config());
    const size_t k = j.find("\"" + key + "\"");
    if (k != std::string::npos)
    {
        const size_t a = j.find_first_not_of(" \t", j.find(':', k) + 1), b = j.find_first_of(",}\r\n", a);
        if (a == std::string::npos || b == std::string::npos) return false;
        j.replace(a, b - a, value);
    }
    else
    {
        const size_t o = j.find('{');
        if (o == std::string::npos) j = "{\n  \"" + key + "\": " + value + "\n}";
        else j.insert(o + 1, "\n  \"" + key + "\": " + value + (j.find('"', o) == std::string::npos ? "\n" : ","));
    }
    return writeAll(p.config(), j);
}

class Updater
{
public:
    enum State { Idle, Checking, UpToDate, Available, Downloading, Ready, Failed };
    std::atomic<int> state{Idle};
    std::atomic<float> pct{0};
    std::string version, notes;       // set before state becomes Available
    uint64_t size = 0;
    std::string testUrl;              // tests only (--update-url)

    ~Updater() { stop = true; if (worker.joinable()) worker.join(); }
    std::string message() { std::lock_guard l(m); return msg; }

    void check(const Paths &p, const std::string &current, bool quiet)
    {
        if (busy()) return;
        begin(Checking);
        worker = std::thread([=, this] {
            std::string e;
            const int r = look(p, current, e);
            if (r < 0) { say(e); state = quiet ? Idle : Failed; }
            else state = r ? Available : UpToDate;
        });
    }
    void download(const Paths &p)
    {
        if (busy()) return;
        begin(Downloading);
        pct = 0;
        worker = std::thread([=, this] {
            std::string e;
            if (fetch(p, e)) state = Ready;
            else { say(e); state = Failed; }
        });
    }
    bool busy() const { return state == Checking || state == Downloading; }

    static fs::path work(const Paths &p) { return p.root / "workspace/update"; }

    // Swaps the new files in (launcher closed for it right after). On any problem everything goes back.
    bool apply(const Paths &p, std::string &error)
    {
        const fs::path neu = work(p) / "new", old = work(p) / "old";
        std::error_code ec;
        fs::remove_all(old, ec);
        fs::create_directories(old / "kit", ec);
        std::vector<std::pair<fs::path, fs::path>> moves;   // what, relative to the main folder
        std::vector<fs::path> parts;
        if (full) parts.push_back("kit/toolchain");
        for (const char *s : {"kit/haven", "kit/runtime", "kit/licenses", "README.txt", "HavenLauncher.exe", "kit/kit.json"}) parts.push_back(s);
        std::vector<fs::path> out, in;
        bool ok = true;
        for (auto &r : parts)
        {
            if (!fs::exists(neu / r, ec)) { error = "The update is not complete."; ok = false; break; }
        }
        for (size_t i = 0; ok && i < parts.size(); ++i)
        {
            const fs::path &r = parts[i];
            if (fs::exists(p.root / r, ec))
            {
                if (!move(p.root / r, old / r)) { ok = false; break; }
                out.push_back(r);
            }
            if (!move(neu / r, p.root / r)) { ok = false; break; }
            in.push_back(r);
        }
        if (ok) return true;
        if (error.empty()) error = "A file is in use or the folder is read-only, so the update was not installed. Nothing was changed.";
        for (auto &r : in) move(p.root / r, neu / r);
        for (auto &r : out) move(old / r, p.root / r);
        return false;
    }

    // At start: finish or undo what a power cut left, then remove old files.
    static void recover(const Paths &p)
    {
        std::error_code ec;
        const fs::path old = work(p) / "old";
        if (fs::exists(old, ec))
        {
            // kit.json is swapped last. If it is still missing or still old, the swap stopped half way: put everything back.
            const bool done = fs::exists(old / "kit/kit.json", ec) && fs::exists(p.kit / "kit.json", ec);
            if (!done)
                for (const char *s : {"kit/toolchain", "kit/haven", "kit/runtime", "kit/licenses", "README.txt", "kit/kit.json"})
                    if (fs::exists(old / s, ec)) { fs::remove_all(p.root / s, ec); move(old / s, p.root / s); }
        }
        fs::remove_all(work(p), ec);
    }

private:
    std::thread worker;
    std::mutex m;
    std::string msg, url, sha;
    bool full = false;
    std::atomic<bool> stop{false};

    void say(const std::string &s) { std::lock_guard l(m); msg = s; }
    void begin(State s) { if (worker.joinable()) worker.join(); say(""); state = s; }
    static bool move(const fs::path &a, const fs::path &b)
    {
        for (int i = 0; i < 15; ++i)   // virus scanners hold new files for a moment
        {
            if (MoveFileExW(a.c_str(), b.c_str(), MOVEFILE_WRITE_THROUGH)) return true;
            Sleep(200);
        }
        return false;
    }

    // GET; data goes to sink. Returns the HTTP status, or 0 with e set.
    int get(const std::string &u, const std::function<bool(const char *, DWORD)> &sink, std::string &e)
    {
        const std::wstring w = widen(u);
        URL_COMPONENTS c{}; c.dwStructSize = sizeof c;
        wchar_t host[256], path[4096];
        c.lpszHostName = host; c.dwHostNameLength = 256; c.lpszUrlPath = path; c.dwUrlPathLength = 4096;
        if (!WinHttpCrackUrl(w.c_str(), 0, 0, &c)) { e = "Bad address."; return 0; }
        const bool tls = c.nScheme == INTERNET_SCHEME_HTTPS;
        if (!tls && testUrl.empty()) { e = "Bad address."; return 0; }
        struct H { HINTERNET h = nullptr; ~H() { if (h) WinHttpCloseHandle(h); } } s, con, r;
        s.h = WinHttpOpen(L"HavenPC-Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
        if (s.h) WinHttpSetTimeouts(s.h, 10000, 10000, 20000, 30000);
        if (s.h) con.h = WinHttpConnect(s.h, host, c.nPort, 0);
        if (con.h) r.h = WinHttpOpenRequest(con.h, L"GET", path, nullptr, nullptr, nullptr, tls ? WINHTTP_FLAG_SECURE : 0);
        DWORD code = 0, n = sizeof code;
        if (!r.h || !WinHttpSendRequest(r.h, L"Accept: application/vnd.github+json, application/octet-stream\r\n", DWORD(-1), nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(r.h, nullptr) ||
            !WinHttpQueryHeaders(r.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &n, nullptr))
        {
            e = "Could not reach GitHub. Check your internet connection.";
            return 0;
        }
        if (code != 200) return int(code);
        std::vector<char> b(1 << 16);
        for (;;)
        {
            if (stop) { e = "Stopped."; return 0; }
            if (!WinHttpReadData(r.h, b.data(), DWORD(b.size()), &n)) { e = "The download was interrupted. Try again."; return 0; }
            if (!n) return 200;
            if (!sink(b.data(), n)) { if (e.empty()) e = "The download could not be saved. Is the disk full?"; return 0; }
        }
    }
    int getText(const std::string &u, std::string &out, std::string &e)
    {
        return get(u, [&](const char *b, DWORD n) { out.append(b, n); if (out.size() > (2u << 20)) { e = "Unexpected answer from GitHub."; return false; } return true; }, e);
    }

    // 1 = newer version, 0 = up to date, -1 = problem
    int look(const Paths &p, const std::string &current, std::string &e)
    {
        const std::string api = testUrl.empty() ? "https://api.github.com/repos/" HAVEN_REPO "/releases/latest" : testUrl + "/latest";
        const std::string home = testUrl.empty() ? "https://github.com/" HAVEN_REPO "/releases/download/" : testUrl + "/";
        std::string j;
        int c = getText(api, j, e);
        if (c == 404) return 0;   // nothing released yet
        if (c == 403 || c == 429) { e = "GitHub is busy. Try again in an hour."; return -1; }
        if (c != 200) { if (e.empty()) e = "GitHub answered with an error (" + std::to_string(c) + ")."; return -1; }
        std::string tag;
        if (!jsonField(j, "tag_name", tag) || versionOf(tag) <= versionOf(current)) return 0;
        std::map<std::string, std::string> files;
        for (size_t at = 0; (at = j.find("\"browser_download_url\"", at)) != std::string::npos; ++at)
        {
            std::string u;
            if (jsonField(j.substr(at, 2048), "browser_download_url", u) && u.compare(0, home.size(), home) == 0)
                files[u.substr(u.rfind('/') + 1)] = u;
        }
        if (!files.count("release.json")) return 0;   // a release without files for the launcher
        std::string r, v, tc, mine, file, sz;
        c = getText(files["release.json"], r, e);
        if (c != 200) { if (e.empty()) e = "The update information could not be read."; return -1; }
        jsonField(r, "toolchain", tc);
        jsonField(readAll(p.kit / "kit.json"), "toolchain", mine);
        full = tc.empty() || tc != mine;
        const std::string k = full ? "full" : "patch";
        if (!jsonField(r, "version", v) || versionOf(v) != versionOf(tag) || !jsonField(r, k, file) || !files.count(file) ||
            !jsonField(r, k + "_size", sz) || !jsonField(r, k + "_sha256", sha) || sha.size() != 64)
        {
            e = "The newest release is not complete yet. Try again later.";
            return -1;
        }
        size = std::strtoull(sz.c_str(), nullptr, 10);
        if (!size || size > (2ull << 30)) { e = "The update information is wrong."; return -1; }
        url = files[file];
        version = v;
        std::string body;
        jsonField(j, "body", body);
        notes.clear();
        std::istringstream in(body);
        for (std::string l; std::getline(in, l);)   // plain text out of simple Markdown
        {
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            l.erase(0, l.find_first_not_of('#') == std::string::npos ? l.size() : l.find_first_not_of('#'));
            for (size_t a; (a = l.find("**")) != std::string::npos;) l.erase(a, 2);
            std::erase(l, '`');
            notes += l + "\n";
        }
        return 1;
    }

    bool fetch(const Paths &p, std::string &e)
    {
        std::error_code ec;
        fs::remove_all(work(p), ec);
        fs::create_directories(work(p), ec);
        if (fs::space(p.root, ec).available < size * 8 + (500u << 20)) { e = "There is not enough free disk space for the update."; return false; }
        const fs::path zip = work(p) / "update.zip";
        uint64_t got = 0;
        std::string hex;
        {
            std::ofstream out(zip, std::ios::binary);
            BCRYPT_ALG_HANDLE a = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
            BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
            BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0);
            const int c = get(url, [&](const char *b, DWORD n) {
                got += n;
                if (got > size) { e = "The download is not the expected file."; return false; }
                BCryptHashData(h, PUCHAR(b), n, 0);
                out.write(b, n);
                pct = 95.f * float(double(got) / double(size));
                return bool(out);
            }, e);
            UCHAR d[32];
            BCryptFinishHash(h, d, 32, 0);
            BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(a, 0);
            for (UCHAR x : d) { char t[3]; std::snprintf(t, 3, "%02x", x); hex += t; }
            out.close();
            if (c != 200) { if (e.empty()) e = "The update could not be downloaded (" + std::to_string(c) + ")."; return false; }
            if (!out) { e = "The download could not be saved. Is the disk full?"; return false; }
        }
        if (got != size || hex != sha) { e = "The download is damaged, so it was not installed. Try again."; fs::remove(zip, ec); return false; }
        // Windows' own unpacker (Windows 10 1803 and later)
        fs::create_directories(work(p) / "new", ec);
        wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        Child c; DWORD err = 0, code = 1;
        const fs::path log = work(p) / "unpack.log";
        if (!startProcess(fs::path(sys) / "tar.exe", {L"-xf", zip.wstring(), L"-C", (work(p) / "new").wstring()}, work(p), {}, &log, c, err))
        {
            e = "The update could not be unpacked (code " + std::to_string(err) + ").";
            return false;
        }
        WaitForSingleObject(c.process, INFINITE);
        GetExitCodeProcess(c.process, &code);
        c.close();
        // both zips hold one folder, HavenPC
        const fs::path in = work(p) / "new/HavenPC";
        std::string v;
        if (code || !jsonField(readAll(in / "kit/kit.json"), "version", v) || versionOf(v) != versionOf(version))
        {
            e = "The update could not be unpacked.";
            return false;
        }
        fs::rename(in, work(p) / "unpacked", ec);
        if (!ec) fs::remove_all(work(p) / "new", ec);
        if (!ec) fs::rename(work(p) / "unpacked", work(p) / "new", ec);
        fs::remove(zip, ec);
        if (ec) { e = "The update could not be unpacked."; return false; }
        pct = 100;
        return true;
    }
};
