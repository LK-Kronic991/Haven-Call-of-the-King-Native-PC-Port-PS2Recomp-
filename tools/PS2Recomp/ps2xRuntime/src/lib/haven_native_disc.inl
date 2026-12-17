// haven-local (patch 35): Native PC disc reading (#10).
//
// Replaces emulated PS2 CDVD sector/ISO/IOP-RPC reads with direct, O(1)-indexed native PC
// file I/O against the extracted/ directory, backed by an LRU pool of open native FILE*
// handles and 64-bit seeking.
//
// Controls:
//   PS2X_NATIVE_DISC=0   Disable native disc reading and revert to the emulated CDVD/IOP path.
//   PS2X_DISC_DIR=<dir>  Explicitly override the extracted/ root directory.
//   PS2X_PERF_LOG=1      Print periodic/summary disc I/O statistics.

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *hModule, wchar_t *lpFilename, unsigned long nSize);
#endif

namespace haven_disc
{
    constexpr uint32_t kSectorSize = 2048u;
    constexpr uint32_t kBaseLbnStart = 0x00100000u;
    constexpr size_t kHandlePoolSize = 32u;

    struct DiscEntry
    {
        std::filesystem::path hostPath;
        std::string relKey; // normalized lowercase forward-slash path
        uint64_t sizeBytes = 0u;
        uint32_t baseLbn = 0u;
        uint32_t sectors = 0u;
    };

    struct OpenHandleSlot
    {
        uint32_t entryIdx = UINT32_MAX;
        std::FILE *fp = nullptr;
        uint64_t filePos = 0u;
        uint64_t lastUseSeq = 0u;
    };

    struct DiscStore
    {
        std::mutex mutex;
        bool indexed = false;
        bool loggedBanner = false;
        std::filesystem::path configuredRoot;
        std::filesystem::path activeRoot;
        std::vector<DiscEntry> entries; // sorted by baseLbn (contiguous ascending)
        std::unordered_map<std::string, uint32_t> byExactKey;
        std::unordered_map<std::string, uint32_t> byLooseKey;
        std::unordered_map<std::string, uint32_t> byLeafKey;
        std::array<OpenHandleSlot, kHandlePoolSize> pool{};
        uint64_t useSeq = 0u;

        // Diagnostics
        std::atomic<uint64_t> statReads{0u};
        std::atomic<uint64_t> statBytesRead{0u};
        std::atomic<uint64_t> statHandleHits{0u};
        std::atomic<uint64_t> statHandleMisses{0u};
        std::atomic<uint64_t> statNuSoundOpens{0u};
        std::atomic<uint64_t> statNuSoundReads{0u};

        ~DiscStore()
        {
            closePoolUnlocked();
        }

        void closePoolUnlocked()
        {
            for (OpenHandleSlot &slot : pool)
            {
                if (slot.fp != nullptr)
                {
                    std::fclose(slot.fp);
                    slot.fp = nullptr;
                }
                slot.entryIdx = UINT32_MAX;
                slot.filePos = 0u;
                slot.lastUseSeq = 0u;
            }
        }
    };

    DiscStore &store()
    {
        static DiscStore s;
        return s;
    }

    std::string toLowerAscii(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char c)
                       { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    bool envDisabled(const char *name)
    {
        const char *v = std::getenv(name);
        if (!v || !*v)
            return false;
        const std::string lower = toLowerAscii(v);
        return lower == "0" || lower == "false" || lower == "off" || lower == "no";
    }

    bool isEnabled()
    {
        // Re-check env var dynamically so tests can toggle PS2X_NATIVE_DISC at runtime.
        return !envDisabled("PS2X_NATIVE_DISC");
    }

    std::string stripVersionSuffix(std::string value)
    {
        const size_t semi = value.rfind(';');
        if (semi == std::string::npos || semi + 1u >= value.size())
            return value;
        for (size_t i = semi + 1u; i < value.size(); ++i)
        {
            if (!std::isdigit(static_cast<unsigned char>(value[i])))
                return value;
        }
        value.erase(semi);
        return value;
    }

    std::string normalizePathKey(std::string_view raw)
    {
        std::string s(raw);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
            s.erase(s.begin());
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
            s.pop_back();

        std::replace(s.begin(), s.end(), '\\', '/');
        std::string lower = toLowerAscii(s);

        static constexpr std::string_view kPrefixes[] = {
            "cdrom0:",
            "cdrom:",
            "host0:",
            "host:",
        };
        for (std::string_view pfx : kPrefixes)
        {
            if (lower.size() >= pfx.size() && lower.compare(0, pfx.size(), pfx) == 0)
            {
                lower.erase(0, pfx.size());
                break;
            }
        }

        while (!lower.empty() && lower.front() == '/')
            lower.erase(lower.begin());

        // Collapse duplicate slashes.
        std::string collapsed;
        collapsed.reserve(lower.size());
        bool prevSlash = false;
        for (char c : lower)
        {
            if (c == '/')
            {
                if (!prevSlash)
                    collapsed.push_back('/');
                prevSlash = true;
            }
            else
            {
                collapsed.push_back(c);
                prevSlash = false;
            }
        }

        return stripVersionSuffix(std::move(collapsed));
    }

    std::string normalizeLooseNumeric(std::string_view value)
    {
        std::string out;
        out.reserve(value.size());
        for (size_t i = 0; i < value.size();)
        {
            if (!std::isdigit(static_cast<unsigned char>(value[i])))
            {
                out.push_back(value[i]);
                ++i;
                continue;
            }
            size_t end = i + 1u;
            while (end < value.size() && std::isdigit(static_cast<unsigned char>(value[end])))
                ++end;
            size_t nz = i;
            while (nz + 1u < end && value[nz] == '0')
                ++nz;
            out.append(value.data() + nz, end - nz);
            i = end;
        }
        return out;
    }

    std::string makeLooseKey(const std::string &relKey)
    {
        const size_t slash = relKey.rfind('/');
        if (slash == std::string::npos)
            return normalizeLooseNumeric(relKey);
        return relKey.substr(0, slash + 1u) + normalizeLooseNumeric(std::string_view(relKey).substr(slash + 1u));
    }

    std::string makeLeafKey(const std::string &relKey)
    {
        const size_t slash = relKey.rfind('/');
        return slash == std::string::npos ? relKey : relKey.substr(slash + 1u);
    }

    std::filesystem::path executableDirectory()
    {
#if defined(_WIN32)
        wchar_t buf[4096]{};
        const unsigned long len = GetModuleFileNameW(nullptr, buf, static_cast<unsigned long>(sizeof(buf) / sizeof(buf[0])));
        if (len > 0 && len < sizeof(buf) / sizeof(buf[0]))
            return std::filesystem::path(buf).parent_path();
#endif
        std::error_code ec;
        return std::filesystem::current_path(ec);
    }

    bool looksLikeExtractedRoot(const std::filesystem::path &dir)
    {
        if (dir.empty())
            return false;
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec) || ec)
            return false;
        if (std::filesystem::is_directory(dir / "DATA", ec) && !ec)
            return true;
        ec.clear();
        if (std::filesystem::is_regular_file(dir / "DLL.DAT", ec) && !ec)
            return true;
        ec.clear();
        if (std::filesystem::is_regular_file(dir / "SYSTEM.CNF", ec) && !ec)
            return true;
        return false;
    }

    std::filesystem::path discoverRoot(const std::filesystem::path &hint)
    {
        std::error_code ec;
        if (const char *envDir = std::getenv("PS2X_DISC_DIR"); envDir && *envDir)
        {
            const std::filesystem::path p = std::filesystem::absolute(std::filesystem::path(envDir), ec).lexically_normal();
            if (!ec && std::filesystem::is_directory(p, ec) && !ec)
                return p;
        }

        if (!hint.empty() && looksLikeExtractedRoot(hint))
            return hint.lexically_normal();

        const std::filesystem::path exeDir = executableDirectory();
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        const std::filesystem::path candidates[] = {
            hint / "extracted",
            exeDir / ".." / "extracted",
            exeDir / "extracted",
            cwd / "extracted",
        };
        for (const auto &cand : candidates)
        {
            ec.clear();
            const std::filesystem::path norm = std::filesystem::absolute(cand, ec).lexically_normal();
            if (!ec && looksLikeExtractedRoot(norm))
                return norm;
        }

        if (!hint.empty())
        {
            ec.clear();
            if (std::filesystem::is_directory(hint, ec) && !ec)
                return hint.lexically_normal();
        }
        return cwd.lexically_normal();
    }

    uint32_t sectorsForBytes(uint64_t bytes)
    {
        const uint64_t sectors = (bytes + (kSectorSize - 1u)) / kSectorSize;
        return sectors > 0u ? static_cast<uint32_t>(sectors) : 1u;
    }

    void ensureIndexedUnlocked(DiscStore &st, const std::filesystem::path &hint)
    {
        const std::filesystem::path targetRoot = discoverRoot(hint.empty() ? st.configuredRoot : hint);
        if (st.indexed && st.activeRoot == targetRoot)
            return;

        st.closePoolUnlocked();
        st.entries.clear();
        st.byExactKey.clear();
        st.byLooseKey.clear();
        st.byLeafKey.clear();
        st.activeRoot = targetRoot;
        st.indexed = true;

        std::error_code ec;
        if (std::filesystem::is_directory(targetRoot, ec) && !ec)
        {
            std::vector<std::pair<std::string, std::pair<std::filesystem::path, uint64_t>>> found;
            for (std::filesystem::recursive_directory_iterator it(
                     targetRoot, std::filesystem::directory_options::skip_permission_denied, ec),
                 end;
                 !ec && it != end;
                 it.increment(ec))
            {
                std::error_code entryEc;
                if (it->is_symlink(entryEc) || entryEc)
                    continue;
                if (!it->is_regular_file(entryEc) || entryEc)
                    continue;

                const uint64_t sz = it->file_size(entryEc);
                if (entryEc)
                    continue;

                const std::filesystem::path rel = std::filesystem::relative(it->path(), targetRoot, entryEc);
                if (entryEc)
                    continue;

                std::string key = normalizePathKey(rel.generic_string());
                if (key.empty())
                    continue;

                found.emplace_back(std::move(key), std::make_pair(it->path(), sz));
            }

            std::sort(found.begin(), found.end(),
                      [](const auto &a, const auto &b)
                      { return a.first < b.first; });

            st.entries.reserve(found.size());
            st.byExactKey.reserve(found.size() * 2u + 16u);
            st.byLooseKey.reserve(found.size() * 2u + 16u);
            st.byLeafKey.reserve(found.size() * 2u + 16u);

            uint32_t nextLbn = kBaseLbnStart;
            for (auto &item : found)
            {
                DiscEntry e;
                e.relKey = std::move(item.first);
                e.hostPath = std::move(item.second.first);
                e.sizeBytes = item.second.second;
                e.baseLbn = nextLbn;
                e.sectors = sectorsForBytes(e.sizeBytes);
                nextLbn += e.sectors + 1u;

                const uint32_t idx = static_cast<uint32_t>(st.entries.size());
                st.byExactKey.emplace(e.relKey, idx);
                const std::string loose = makeLooseKey(e.relKey);
                if (!loose.empty())
                    st.byLooseKey.emplace(loose, idx);
                const std::string leaf = makeLeafKey(e.relKey);
                if (!leaf.empty())
                    st.byLeafKey.emplace(leaf, idx);
                st.entries.push_back(std::move(e));
            }
        }

        if (!st.loggedBanner)
        {
            st.loggedBanner = true;
            std::fprintf(stderr,
                         "[haven-disc] Native PC disc reader active (root=\"%s\", %zu files indexed, PS2X_NATIVE_DISC=0 to disable)\n",
                         st.activeRoot.string().c_str(), st.entries.size());
        }
    }

    uint32_t findEntryUnlocked(DiscStore &st, std::string_view ps2Path)
    {
        const std::string key = normalizePathKey(ps2Path);
        if (key.empty())
            return UINT32_MAX;

        if (auto it = st.byExactKey.find(key); it != st.byExactKey.end())
            return it->second;

        const std::string loose = makeLooseKey(key);
        if (auto it = st.byLooseKey.find(loose); it != st.byLooseKey.end())
            return it->second;

        // Only fall back to leaf lookup when the caller gave a bare filename (no directory).
        // Never cross-match a missing file inside a subdirectory (e.g. DATA/BIN/FERRA/TREE.RW3)
        // to an unrelated directory!
        if (key.find('/') == std::string::npos)
        {
            if (auto it = st.byLeafKey.find(key); it != st.byLeafKey.end())
                return it->second;
        }
        return UINT32_MAX;
    }

    uint32_t findEntryByLbnUnlocked(const DiscStore &st, uint32_t lbn)
    {
        if (st.entries.empty() || lbn < kBaseLbnStart)
            return UINT32_MAX;
        auto it = std::upper_bound(
            st.entries.begin(), st.entries.end(), lbn,
            [](uint32_t target, const DiscEntry &e)
            { return target < e.baseLbn; });
        if (it == st.entries.begin())
            return UINT32_MAX;
        --it;
        if (lbn >= it->baseLbn && lbn < it->baseLbn + it->sectors)
            return static_cast<uint32_t>(it - st.entries.begin());
        return UINT32_MAX;
    }

    std::FILE *openNativeReadOnly(const std::filesystem::path &path)
    {
#if defined(_WIN32)
        return ::_wfopen(path.c_str(), L"rb");
#else
        return std::fopen(path.string().c_str(), "rb");
#endif
    }

    bool seekNative64(std::FILE *fp, uint64_t offset)
    {
#if defined(_WIN32)
        if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            return false;
        return ::_fseeki64(fp, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
        if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
            return false;
        return ::fseeko(fp, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
    }

    OpenHandleSlot *acquireHandleUnlocked(DiscStore &st, uint32_t entryIdx)
    {
        if (entryIdx >= st.entries.size())
            return nullptr;

        OpenHandleSlot *lru = &st.pool[0];
        for (OpenHandleSlot &slot : st.pool)
        {
            if (slot.fp != nullptr && slot.entryIdx == entryIdx)
            {
                slot.lastUseSeq = ++st.useSeq;
                st.statHandleHits.fetch_add(1u, std::memory_order_relaxed);
                return &slot;
            }
            if (slot.fp == nullptr)
            {
                lru = &slot;
            }
            else if (lru->fp != nullptr && slot.lastUseSeq < lru->lastUseSeq)
            {
                lru = &slot;
            }
        }

        if (lru->fp != nullptr)
        {
            std::fclose(lru->fp);
            lru->fp = nullptr;
            lru->entryIdx = UINT32_MAX;
            lru->filePos = 0u;
        }

        std::FILE *fp = openNativeReadOnly(st.entries[entryIdx].hostPath);
        if (!fp)
            return nullptr;

        lru->entryIdx = entryIdx;
        lru->fp = fp;
        lru->filePos = 0u;
        lru->lastUseSeq = ++st.useSeq;
        st.statHandleMisses.fetch_add(1u, std::memory_order_relaxed);
        return lru;
    }

    bool readEntryUnlocked(DiscStore &st,
                           uint32_t entryIdx,
                           uint64_t offsetBytes,
                           uint8_t *dst,
                           size_t byteCount,
                           bool zeroPadTail,
                           size_t *actualReadOut)
    {
        if (actualReadOut)
            *actualReadOut = 0u;
        if (!dst && byteCount != 0u)
            return false;
        if (entryIdx >= st.entries.size())
            return false;

        const DiscEntry &e = st.entries[entryIdx];
        if (byteCount == 0u)
            return true;

        if (offsetBytes >= e.sizeBytes)
        {
            if (zeroPadTail)
                std::memset(dst, 0, byteCount);
            return true;
        }

        const size_t avail = static_cast<size_t>(std::min<uint64_t>(byteCount, e.sizeBytes - offsetBytes));
        OpenHandleSlot *slot = acquireHandleUnlocked(st, entryIdx);
        if (!slot)
            return false;

        if (slot->filePos != offsetBytes)
        {
            if (!seekNative64(slot->fp, offsetBytes))
            {
                std::clearerr(slot->fp);
                return false;
            }
            slot->filePos = offsetBytes;
        }

        const size_t got = std::fread(dst, 1u, avail, slot->fp);
        if (got < avail && std::ferror(slot->fp))
        {
            std::clearerr(slot->fp);
            // Force re-seek on next read.
            slot->filePos = UINT64_MAX;
            return false;
        }

        slot->filePos = offsetBytes + got;
        if (zeroPadTail && got < byteCount)
            std::memset(dst + got, 0, byteCount - got);

        st.statReads.fetch_add(1u, std::memory_order_relaxed);
        st.statBytesRead.fetch_add(got, std::memory_order_relaxed);
        if (actualReadOut)
            *actualReadOut = got;
        return true;
    }
} // namespace haven_disc

extern "C"
{
    bool havenNativeDiscEnabled()
    {
        return haven_disc::isEnabled();
    }

    void havenNativeDiscSetRoot(const char *rootUtf8)
    {
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        std::filesystem::path nextRoot = (rootUtf8 && *rootUtf8) ? std::filesystem::path(rootUtf8) : std::filesystem::path{};
        if (st.configuredRoot != nextRoot)
        {
            st.configuredRoot = std::move(nextRoot);
            st.indexed = false;
            st.closePoolUnlocked();
        }
    }

    void havenNativeDiscResetCache()
    {
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        st.indexed = false;
        st.closePoolUnlocked();
    }

    void havenNativeDiscInit()
    {
        if (!haven_disc::isEnabled())
            return;
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        haven_disc::ensureIndexedUnlocked(st, {});
    }

    bool havenNativeDiscResolvePathC(const char *rootHintUtf8,
                                     const char *ps2Path,
                                     char *hostPathBuf,
                                     size_t hostPathBufSize,
                                     uint64_t *sizeBytesOut,
                                     uint32_t *baseLbnOut,
                                     uint32_t *sectorsOut,
                                     uint32_t *entryIdxOut)
    {
        if (!ps2Path || !*ps2Path)
            return false;
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        const std::filesystem::path hint = (rootHintUtf8 && *rootHintUtf8) ? std::filesystem::path(rootHintUtf8) : std::filesystem::path{};
        haven_disc::ensureIndexedUnlocked(st, hint);

        const uint32_t idx = haven_disc::findEntryUnlocked(st, ps2Path);
        if (idx == UINT32_MAX)
            return false;

        const haven_disc::DiscEntry &e = st.entries[idx];
        if (hostPathBuf && hostPathBufSize > 0u)
        {
            const std::string s = e.hostPath.string();
            const size_t n = std::min(s.size(), hostPathBufSize - 1u);
            std::memcpy(hostPathBuf, s.data(), n);
            hostPathBuf[n] = '\0';
        }
        if (sizeBytesOut)
            *sizeBytesOut = e.sizeBytes;
        if (baseLbnOut)
            *baseLbnOut = e.baseLbn;
        if (sectorsOut)
            *sectorsOut = e.sectors;
        if (entryIdxOut)
            *entryIdxOut = idx;
        return true;
    }

    bool havenNativeDiscFindByLbnC(uint32_t lbn,
                                   uint32_t *entryIdxOut,
                                   uint32_t *baseLbnOut,
                                   uint32_t *sectorsOut,
                                   uint64_t *sizeBytesOut,
                                   char *hostPathBuf,
                                   size_t hostPathBufSize)
    {
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        haven_disc::ensureIndexedUnlocked(st, {});

        const uint32_t idx = haven_disc::findEntryByLbnUnlocked(st, lbn);
        if (idx == UINT32_MAX)
            return false;

        const haven_disc::DiscEntry &e = st.entries[idx];
        if (entryIdxOut)
            *entryIdxOut = idx;
        if (baseLbnOut)
            *baseLbnOut = e.baseLbn;
        if (sectorsOut)
            *sectorsOut = e.sectors;
        if (sizeBytesOut)
            *sizeBytesOut = e.sizeBytes;
        if (hostPathBuf && hostPathBufSize > 0u)
        {
            const std::string s = e.hostPath.string();
            const size_t n = std::min(s.size(), hostPathBufSize - 1u);
            std::memcpy(hostPathBuf, s.data(), n);
            hostPathBuf[n] = '\0';
        }
        return true;
    }

    bool havenNativeDiscReadEntry(uint32_t entryIdx,
                                  uint64_t offsetBytes,
                                  uint8_t *dst,
                                  size_t byteCount,
                                  bool zeroPadTail,
                                  size_t *actualReadOut)
    {
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        haven_disc::ensureIndexedUnlocked(st, {});
        return haven_disc::readEntryUnlocked(st, entryIdx, offsetBytes, dst, byteCount, zeroPadTail, actualReadOut);
    }

    bool havenNativeDiscReadLbn(uint32_t lbn, uint32_t sectors, uint8_t *dst, size_t byteCount)
    {
        (void)sectors;
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        haven_disc::ensureIndexedUnlocked(st, {});

        const uint32_t idx = haven_disc::findEntryByLbnUnlocked(st, lbn);
        if (idx == UINT32_MAX)
            return false;

        const uint64_t offset = static_cast<uint64_t>(lbn - st.entries[idx].baseLbn) * haven_disc::kSectorSize;
        return haven_disc::readEntryUnlocked(st, idx, offset, dst, byteCount, true, nullptr);
    }

    void havenNativeDiscRecordNuSoundOpen()
    {
        haven_disc::store().statNuSoundOpens.fetch_add(1u, std::memory_order_relaxed);
    }

    void havenNativeDiscRecordNuSoundRead()
    {
        haven_disc::store().statNuSoundReads.fetch_add(1u, std::memory_order_relaxed);
    }

    void havenNativeDiscGetStats(uint64_t *filesIndexedOut,
                                 uint64_t *readsOut,
                                 uint64_t *bytesReadOut,
                                 uint64_t *nuSoundOpensOut,
                                 uint64_t *nuSoundReadsOut)
    {
        auto &st = haven_disc::store();
        std::lock_guard<std::mutex> lock(st.mutex);
        haven_disc::ensureIndexedUnlocked(st, {});
        if (filesIndexedOut)
            *filesIndexedOut = static_cast<uint64_t>(st.entries.size());
        if (readsOut)
            *readsOut = st.statReads.load(std::memory_order_relaxed);
        if (bytesReadOut)
            *bytesReadOut = st.statBytesRead.load(std::memory_order_relaxed);
        if (nuSoundOpensOut)
            *nuSoundOpensOut = st.statNuSoundOpens.load(std::memory_order_relaxed);
        if (nuSoundReadsOut)
            *nuSoundReadsOut = st.statNuSoundReads.load(std::memory_order_relaxed);
    }
}
