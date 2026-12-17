// haven-local (patch 36): Native PC memory card helper (#11).
//
// Replaces emulated PS2 MCMAN.IRX / MCSERV.IRX + 8 MB raw .ps2 virtual card
// images with normal PC save files under <game_root>/saves/mc0 (and mc1),
// configurable via PS2X_SAVE_DIR. Set PS2X_NATIVE_MC=0 to fall back to the
// legacy IOP MCMAN/MCSERV + extracted/mc0 path.

#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef NOGDI
#define NOGDI
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <windows.h>
#endif

namespace haven_mc
{
    inline std::string toLowerCopy(std::string s)
    {
        for (char &c : s)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    inline bool envDisabled(const char *name)
    {
        const char *v = std::getenv(name);
        if (!v || !*v)
            return false;
        const std::string low = toLowerCopy(v);
        return (low == "0" || low == "false" || low == "off" || low == "no");
    }

    inline bool envEnabled(const char *name)
    {
        const char *v = std::getenv(name);
        if (!v || !*v)
            return false;
        const std::string low = toLowerCopy(v);
        return (low == "1" || low == "true" || low == "on" || low == "yes");
    }

    inline std::filesystem::path executableDirectory()
    {
#ifdef _WIN32
        wchar_t buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
        if (len > 0 && len < std::size(buf))
        {
            return std::filesystem::path(buf).parent_path();
        }
#endif
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        return ec ? std::filesystem::path(".") : cwd;
    }

    inline std::filesystem::path resolveNativeMc0Root(const std::filesystem::path &elfDirectory)
    {
        std::error_code ec;

        // 1. Explicit override via PS2X_SAVE_DIR.
        if (const char *saveDir = std::getenv("PS2X_SAVE_DIR"); saveDir && *saveDir)
        {
            std::filesystem::path p(saveDir);
            p = std::filesystem::absolute(p, ec);
            if (ec)
            {
                ec.clear();
                p = std::filesystem::path(saveDir);
            }
            p = p.lexically_normal();
            if (toLowerCopy(p.filename().string()) == "mc0")
                return p;
            return (p / "mc0").lexically_normal();
        }

        // 2. If elfDirectory is <game_root>/extracted, place saves at <game_root>/saves/mc0.
        if (!elfDirectory.empty())
        {
            const std::filesystem::path normElf = elfDirectory.lexically_normal();
            if (toLowerCopy(normElf.filename().string()) == "extracted" && normElf.has_parent_path())
            {
                return (normElf.parent_path() / "saves" / "mc0").lexically_normal();
            }
        }

        // 3. If executable lives in <game_root>/game/Haven.exe, place saves at <game_root>/saves/mc0.
        const std::filesystem::path exeDir = executableDirectory().lexically_normal();
        if (!exeDir.empty())
        {
            if (toLowerCopy(exeDir.filename().string()) == "game" && exeDir.has_parent_path())
            {
                return (exeDir.parent_path() / "saves" / "mc0").lexically_normal();
            }
        }

        // 4. Fallback: <elfDirectory>/saves/mc0 or <exeDir>/saves/mc0.
        if (!elfDirectory.empty())
        {
            return (elfDirectory / "saves" / "mc0").lexically_normal();
        }
        return (exeDir / "saves" / "mc0").lexically_normal();
    }

    inline bool directoryHasRegularFiles(const std::filesystem::path &dir)
    {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec || !std::filesystem::is_directory(dir, ec) || ec)
            return false;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(
                 dir, std::filesystem::directory_options::skip_permission_denied, ec))
        {
            if (ec)
                break;
            std::error_code fileEc;
            if (entry.is_regular_file(fileEc) && !fileEc)
                return true;
        }
        return false;
    }

    inline void migrateLegacySlotIfNeeded(const std::filesystem::path &legacyRoot,
                                          const std::filesystem::path &nativeRoot)
    {
        std::error_code ec;
        if (legacyRoot.empty() || nativeRoot.empty())
            return;
        const auto normLegacy = legacyRoot.lexically_normal();
        const auto normNative = nativeRoot.lexically_normal();
        if (toLowerCopy(normLegacy.string()) == toLowerCopy(normNative.string()))
            return;
        if (!directoryHasRegularFiles(normLegacy))
            return;
        if (directoryHasRegularFiles(normNative))
            return; // User already has saves in the native location; never overwrite.

        std::filesystem::create_directories(normNative, ec);
        if (ec)
            return;

        size_t copiedFiles = 0;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(
                 normLegacy, std::filesystem::directory_options::skip_permission_denied, ec))
        {
            if (ec)
                break;
            std::error_code relEc;
            const auto rel = std::filesystem::relative(entry.path(), normLegacy, relEc);
            if (relEc || rel.empty())
                continue;
            const auto dst = normNative / rel;
            std::error_code opEc;
            if (entry.is_directory(opEc) && !opEc)
            {
                std::filesystem::create_directories(dst, opEc);
            }
            else if (entry.is_regular_file(opEc) && !opEc)
            {
                std::filesystem::create_directories(dst.parent_path(), opEc);
                opEc.clear();
                if (!std::filesystem::exists(dst, opEc) && !opEc)
                {
                    std::filesystem::copy_file(entry.path(), dst, std::filesystem::copy_options::none, opEc);
                    if (!opEc)
                        ++copiedFiles;
                }
            }
        }

        if (copiedFiles > 0)
        {
            std::fprintf(stderr,
                         "[haven-mc] Migrated %zu legacy save file(s) from \"%s\" to \"%s\"\n",
                         copiedFiles,
                         normLegacy.string().c_str(),
                         normNative.string().c_str());
        }
    }

    inline FILE *fopenPath(const std::filesystem::path &path, const char *mode)
    {
#ifdef _WIN32
        wchar_t wmode[16]{};
        size_t i = 0;
        for (; mode && mode[i] && i + 1 < std::size(wmode); ++i)
        {
            wmode[i] = static_cast<wchar_t>(static_cast<unsigned char>(mode[i]));
        }
        wmode[i] = L'\0';
        return _wfopen(path.c_str(), wmode);
#else
        return std::fopen(path.c_str(), mode);
#endif
    }

    inline bool atomicReplaceFile(const std::filesystem::path &tmpPath,
                                  const std::filesystem::path &dstPath)
    {
#ifdef _WIN32
        if (MoveFileExW(tmpPath.c_str(),
                        dstPath.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
        {
            return true;
        }
        // Fallback if MoveFileExW fails across volumes or transient lock.
        std::error_code ec;
        std::filesystem::remove(dstPath, ec);
        ec.clear();
        std::filesystem::rename(tmpPath, dstPath, ec);
        return !ec;
#else
        std::error_code ec;
        std::filesystem::rename(tmpPath, dstPath, ec);
        return !ec;
#endif
    }

    inline bool isTempSaveArtifact(const std::string &filename)
    {
        constexpr const char *kSuffix = ".haven_mc_tmp";
        const size_t suffixLen = std::strlen(kSuffix);
        if (filename.size() < suffixLen)
            return false;
        return toLowerCopy(filename.substr(filename.size() - suffixLen)) == kSuffix;
    }

    inline std::mutex &bannerMutex()
    {
        static std::mutex m;
        return m;
    }

    inline bool &bannerPrinted()
    {
        static bool printed = false;
        return printed;
    }

    inline void logStartupBannerOnce(const std::filesystem::path &mc0Root)
    {
        std::lock_guard<std::mutex> lock(bannerMutex());
        if (bannerPrinted())
            return;
        bannerPrinted() = true;
        std::fprintf(stderr,
                     "[haven-mc] Native PC save files active (dir=\"%s\", PS2X_NATIVE_MC=0 to disable)\n",
                     mc0Root.string().c_str());
    }
} // namespace haven_mc

extern "C" bool havenNativeMcEnabled()
{
    return !haven_mc::envDisabled("PS2X_NATIVE_MC");
}

extern "C" bool havenNativeMcTraceEnabled()
{
    return haven_mc::envEnabled("PS2X_MC_TRACE");
}

extern "C" bool havenNativeMcIsMcIrx(const char *modulePath)
{
    if (!modulePath || !*modulePath)
        return false;
    std::string s(modulePath);
    const size_t slash = s.find_last_of("/\\:");
    if (slash != std::string::npos)
        s = s.substr(slash + 1u);
    const size_t semi = s.find(';');
    if (semi != std::string::npos)
        s.resize(semi);
    s = haven_mc::toLowerCopy(s);
    return (s == "mcman.irx" || s == "xmcman.irx" || s == "mcserv.irx" || s == "xmcserv.irx");
}

extern "C" void havenNativeMcResolveRootC(const char *elfDirUtf8, char *outBuf, size_t outBufSize)
{
    if (!outBuf || outBufSize == 0u)
        return;
    outBuf[0] = '\0';
    const std::filesystem::path elfDir =
        (elfDirUtf8 && *elfDirUtf8) ? std::filesystem::path(elfDirUtf8) : std::filesystem::path{};
    const std::filesystem::path resolved = haven_mc::resolveNativeMc0Root(elfDir);

    const char *explicitSaveDir = std::getenv("PS2X_SAVE_DIR");
    if (!elfDir.empty() && (!explicitSaveDir || !*explicitSaveDir))
    {
        const std::filesystem::path legacyMc0 = (elfDir / "mc0").lexically_normal();
        const std::filesystem::path legacyMc1 = (elfDir / "mc1").lexically_normal();
        const std::filesystem::path nativeMc1 = (resolved.parent_path() / "mc1").lexically_normal();
        haven_mc::migrateLegacySlotIfNeeded(legacyMc0, resolved);
        haven_mc::migrateLegacySlotIfNeeded(legacyMc1, nativeMc1);
    }

    haven_mc::logStartupBannerOnce(resolved);

    const std::string str = resolved.string();
    const size_t n = std::min(str.size(), outBufSize - 1u);
    std::memcpy(outBuf, str.data(), n);
    outBuf[n] = '\0';
}
