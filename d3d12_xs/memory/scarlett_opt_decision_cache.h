#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

namespace pc_compat::memory {

enum class OptDecisionDomain : uint16_t {
    AdapterCapability = 1u,
    ComputeRootKernel = 2u,
    ComputeRootVaClass = 3u,
    RootTableSpan = 4u,
    ShaderOptPath = 5u,
    ResourceOptPath = 6u,
    DescriptorSlotClass = 7u,
    CallerRva = 8u,
    Custom = 100u,
};

struct OptDecisionFingerprint {
    uint64_t adapterLuid = 0ull;
    uint64_t driverVersion = 0ull;
    uint64_t configHash = 0ull;
};

inline uint64_t PackAdapterLuid(LUID luid) noexcept
{
    return static_cast<uint64_t>(static_cast<uint32_t>(luid.LowPart)) |
           (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32u);
}

namespace opt_cache_detail {

inline uint64_t Mix64(uint64_t a, uint64_t b) noexcept
{
#if defined(_MSC_VER) && defined(_M_X64)
    uint64_t hi = 0ull;
    const uint64_t lo = _umul128(a, b, &hi);
    return lo ^ hi;
#else
    uint64_t h = (a ^ b) * 0xBF58476D1CE4E5B9ull;
    h ^= h >> 30u;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31u);
#endif
}

inline uint64_t HashWideString(const wchar_t* str) noexcept
{
    if (!str) {
        return 0ull;
    }
    uint64_t h = 0xCBF29CE484222325ull;
    for (const wchar_t* p = str; *p != L'\0'; ++p) {
        h ^= static_cast<uint64_t>(static_cast<uint16_t>(*p));
        h *= 0x100000001B3ull;
    }
    return h;
}

inline bool IsDisableToken(const wchar_t* s) noexcept
{
    if (!s || s[0] == L'\0') {
        return false;
    }
    if (s[0] == L'0' && s[1] == L'\0') {
        return true;
    }
    auto lowerEq = [](wchar_t a, wchar_t b) noexcept -> bool {
        if (a >= L'A' && a <= L'Z') {
            a = static_cast<wchar_t>(a - L'A' + L'a');
        }
        return a == b;
    };
    if (lowerEq(s[0], L'o') && lowerEq(s[1], L'f') && lowerEq(s[2], L'f') && s[3] == L'\0') {
        return true;
    }
    if (lowerEq(s[0], L'n') && lowerEq(s[1], L'o') && lowerEq(s[2], L'n') &&
        lowerEq(s[3], L'e') && s[4] == L'\0') {
        return true;
    }
    return false;
}

inline bool ReadEnvWide(const wchar_t* name, std::wstring& out) noexcept
{
    out.clear();
    if (!name || name[0] == L'\0') {
        return false;
    }
    wchar_t stackBuf[512]{};
    const DWORD n = ::GetEnvironmentVariableW(name, stackBuf, static_cast<DWORD>(std::size(stackBuf)));
    if (n == 0u) {
        return false;
    }
    if (n < std::size(stackBuf)) {
        try {
            out.assign(stackBuf, n);
            return !out.empty();
        } catch (...) {
            return false;
        }
    }
    try {
        std::wstring buf(static_cast<size_t>(n), L'\0');
        const DWORD n2 = ::GetEnvironmentVariableW(name, buf.data(), n);
        if (n2 == 0u || n2 >= n) {
            return false;
        }
        buf.resize(n2);
        out = std::move(buf);
        return !out.empty();
    } catch (...) {
        return false;
    }
}

inline bool EnsureParentDirectoryExists(const std::wstring& filePath) noexcept
{
    const size_t sep = filePath.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep == 0u) {
        return true;
    }
    try {
        std::wstring dir = filePath.substr(0u, sep);
        if (dir.empty()) {
            return true;
        }
        for (size_t i = 0u; i < dir.size(); ++i) {
            if (dir[i] == L'/') {
                dir[i] = L'\\';
            }
        }
        size_t pos = 0u;
        if (dir.size() >= 2u && dir[1] == L':') {
            pos = 3u;
        } else if (dir.size() >= 2u && dir[0] == L'\\' && dir[1] == L'\\') {
            const size_t share = dir.find(L'\\', 2u);
            if (share == std::wstring::npos) {
                return false;
            }
            const size_t afterShare = dir.find(L'\\', share + 1u);
            pos = (afterShare == std::wstring::npos) ? dir.size() : (afterShare + 1u);
        }
        while (pos <= dir.size()) {
            const size_t next = dir.find(L'\\', pos);
            const std::wstring prefix = (next == std::wstring::npos) ? dir : dir.substr(0u, next);
            if (!prefix.empty()) {
                if (!::CreateDirectoryW(prefix.c_str(), nullptr)) {
                    const DWORD err = ::GetLastError();
                    if (err != ERROR_ALREADY_EXISTS) {
                        const DWORD attrs = ::GetFileAttributesW(prefix.c_str());
                        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                            return false;
                        }
                    }
                }
            }
            if (next == std::wstring::npos) {
                break;
            }
            pos = next + 1u;
        }
        return true;
    } catch (...) {
        return false;
    }
}

inline bool WriteAllBytes(HANDLE file, const void* data, size_t bytes) noexcept
{
    const auto* p = static_cast<const uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0u) {
        const DWORD chunk = (remaining > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(remaining);
        DWORD written = 0u;
        if (!::WriteFile(file, p, chunk, &written, nullptr) || written != chunk) {
            return false;
        }
        p += written;
        remaining -= written;
    }
    return true;
}

inline bool ReadAllBytes(HANDLE file, void* data, size_t bytes) noexcept
{
    auto* p = static_cast<uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0u) {
        const DWORD chunk = (remaining > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(remaining);
        DWORD got = 0u;
        if (!::ReadFile(file, p, chunk, &got, nullptr) || got == 0u) {
            return false;
        }
        p += got;
        remaining -= got;
    }
    return true;
}

inline uint32_t ComputeChecksum32(const void* data, size_t bytes, uint32_t seed = 0x811C9DC5u) noexcept
{
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t h = seed;
    for (size_t i = 0u; i < bytes; ++i) {
        h ^= static_cast<uint32_t>(p[i]);
        h *= 0x01000193u;
    }
    return h;
}

inline uint32_t PackNonZeroGeneration(uint64_t epoch) noexcept
{
    const uint32_t low = static_cast<uint32_t>(epoch & 0x7FFFFFFFull);
    return low | 0x80000000u;
}

} // namespace opt_cache_detail

inline uint64_t MakeOptDecisionKey(
    OptDecisionDomain domain,
    uint64_t id0,
    uint64_t id1 = 0ull) noexcept
{
    const uint64_t domTag =
        (static_cast<uint64_t>(static_cast<uint16_t>(domain)) * 0x9E3779B97F4A7C15ull) ^
        0xA0761D6478BD642Full;
    const uint64_t h0 = opt_cache_detail::Mix64(id0 ^ domTag, 0xE7037ED1A0B428DBull);
    const uint64_t h1 = opt_cache_detail::Mix64(id1 ^ 0x8EBC6AF09C88C6E3ull, 0x589965CC75374CC3ull);
    return opt_cache_detail::Mix64((h0 + h1) ^ 0x517CC1B727220A95ull, domTag ^ 0x94D049BB133111EBull);
}

// Bounded, sharded, lock-free-read optimization decision store.
//
// - Reads (TryGet / TryGetWithGeneration) use per-set seqlocks over atomic fields:
//   zero mutexes, zero atomic RMWs, zero shared cache-line writes on hot hits/misses.
// - Writes (Put / Invalidate) serialize only on a 64-shard SRWLOCK and skip locking
//   completely when an identical decision is already cached.
// - Optional disk persistence writes a compact versioned binary file atomically via
//   MoveFileExW only when persistent entries are dirty, and cleanly invalidates on
//   format version, adapter LUID, driver version, config hash, or checksum mismatch.
#pragma warning(push)
#pragma warning(disable : 4324)
class OptDecisionCache {
public:
    static constexpr size_t kShardCount = 64u;
    static constexpr size_t kSetsPerShard = 16u;
    static constexpr size_t kNumSets = kShardCount * kSetsPerShard; // 1024 sets
    static constexpr size_t kWays = 4u;
    static constexpr size_t kMaxEntries = kNumSets * kWays;         // 4096 entries
    static constexpr uint32_t kDiskMagic = 0x434F4353u;             // "SCOC"
    static constexpr uint32_t kDiskFormatVersion = 1u;
    static constexpr size_t kMaxDiskFileBytes = 4u * 1024u * 1024u;

    struct Stats {
        uint64_t inserts = 0ull;
        uint64_t updates = 0ull;
        uint64_t evictions = 0ull;
        size_t activeEntries = 0u;
        size_t persistentEntries = 0u;
        uint64_t diskLoads = 0ull;
        uint64_t diskSaves = 0ull;
        uint64_t diskInvalidations = 0ull;
        bool dirty = false;
    };

    OptDecisionCache() noexcept = default;

    ~OptDecisionCache() noexcept
    {
        if (autoFlushOnDestroy_.load(std::memory_order_acquire) &&
            dirty_.load(std::memory_order_acquire)) {
            (void)SaveToDisk(false);
        }
    }

    OptDecisionCache(const OptDecisionCache&) = delete;
    OptDecisionCache& operator=(const OptDecisionCache&) = delete;

    static OptDecisionCache& Global() noexcept
    {
        static OptDecisionCache s_instance;
        return s_instance;
    }

    static uint32_t EpochToGeneration(uint64_t epoch) noexcept
    {
        return opt_cache_detail::PackNonZeroGeneration(epoch);
    }

    uint32_t CurrentGeneration() const noexcept
    {
        return globalGeneration_.load(std::memory_order_acquire);
    }

    uint32_t BumpGeneration() noexcept
    {
        uint32_t cur = globalGeneration_.load(std::memory_order_relaxed);
        for (;;) {
            const uint32_t next = (cur == 0xFFFFFFFFu) ? 1u : (cur + 1u);
            if (globalGeneration_.compare_exchange_weak(
                    cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return next;
            }
        }
    }

    // Lock-free, read-only hot-path lookup. Performs zero writes to shared memory.
    bool TryGet(uint64_t key, uint32_t& outDecision, uint32_t* outGeneration = nullptr) const noexcept
    {
        return TryGetInternal(key, outDecision, outGeneration, nullptr);
    }

    bool TryGetWithGeneration(
        uint64_t key,
        uint32_t expectedGeneration,
        uint32_t& outDecision) const noexcept
    {
        if (expectedGeneration == 0u) {
            return false;
        }
        uint32_t gen = 0u;
        uint32_t dec = 0u;
        if (!TryGet(key, dec, &gen) || gen != expectedGeneration) {
            return false;
        }
        outDecision = dec;
        return true;
    }

    // Inserts or updates a decision. If generation == 0, uses CurrentGeneration().
    // Transient pointer-keyed runtime decisions should pass persistent = false so they
    // stay purely in memory and never trigger disk writes.
    void Put(uint64_t key, uint32_t decision, uint32_t generation = 0u, bool persistent = true) noexcept
    {
        const uint32_t effectiveGen = (generation != 0u)
            ? generation
            : globalGeneration_.load(std::memory_order_acquire);
        const uint32_t safeGen = (effectiveGen != 0u) ? effectiveGen : 1u;

        // Lock-free no-op short-circuit for already-identical entries.
        uint32_t existingDec = 0u;
        uint32_t existingGen = 0u;
        bool existingPersist = false;
        if (TryGetInternal(key, existingDec, &existingGen, &existingPersist) &&
            existingDec == decision && existingGen == safeGen && (!persistent || existingPersist)) {
            return;
        }

        const size_t setGlobalIdx = SetIndexForKey(key);
        Shard& shard = shards_[setGlobalIdx / kSetsPerShard];
        Set& set = shard.sets[setGlobalIdx % kSetsPerShard];
        const uint64_t packed = PackValue(decision, safeGen);

        SrwExclusiveLock lock(shard.mutex);

        const uint8_t curPersistMask = set.persistMask.load(std::memory_order_relaxed);
        size_t targetWay = kWays;
        size_t emptyWay = kWays;
        size_t nonPersistWay = kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
            const uint32_t g = static_cast<uint32_t>(p >> 32u);
            if (g == 0u) {
                if (emptyWay == kWays) {
                    emptyWay = w;
                }
                continue;
            }
            if (set.ways[w].key.load(std::memory_order_relaxed) == key) {
                targetWay = w;
                break;
            }
            if ((curPersistMask & static_cast<uint8_t>(1u << w)) == 0u && nonPersistWay == kWays) {
                nonPersistWay = w;
            }
        }

        if (targetWay < kWays) {
            const uint64_t oldPacked = set.ways[targetWay].packed.load(std::memory_order_relaxed);
            const uint8_t bit = static_cast<uint8_t>(1u << targetWay);
            const bool wasPersistent = (curPersistMask & bit) != 0u;
            const bool newPersistent = persistent || wasPersistent;
            if (oldPacked == packed && wasPersistent == newPersistent) {
                return;
            }
            const uint32_t s = set.seq.load(std::memory_order_relaxed);
            set.seq.store(s + 1u, std::memory_order_release);
            set.ways[targetWay].packed.store(packed, std::memory_order_relaxed);
            if (newPersistent) {
                set.persistMask.store(static_cast<uint8_t>(curPersistMask | bit), std::memory_order_relaxed);
            }
            set.seq.store(s + 2u, std::memory_order_release);
            ++shard.updates;
            if (newPersistent && (oldPacked != packed || !wasPersistent)) {
                dirty_.store(true, std::memory_order_release);
            }
            return;
        }

        size_t victim = emptyWay;
        bool evicted = false;
        if (victim == kWays) {
            evicted = true;
            if (persistent && nonPersistWay < kWays) {
                victim = nonPersistWay;
            } else {
                victim = static_cast<size_t>(set.nextVictim & (kWays - 1u));
                set.nextVictim = static_cast<uint8_t>((victim + 1u) & (kWays - 1u));
            }
        }

        const uint8_t bit = static_cast<uint8_t>(1u << victim);
        const bool evictedPersistent = evicted && ((curPersistMask & bit) != 0u);
        const uint8_t nextMask = persistent
            ? static_cast<uint8_t>(curPersistMask | bit)
            : static_cast<uint8_t>(curPersistMask & static_cast<uint8_t>(~bit));
        const uint32_t s = set.seq.load(std::memory_order_relaxed);
        set.seq.store(s + 1u, std::memory_order_release);
        set.ways[victim].key.store(key, std::memory_order_relaxed);
        set.ways[victim].packed.store(packed, std::memory_order_relaxed);
        set.persistMask.store(nextMask, std::memory_order_relaxed);
        set.seq.store(s + 2u, std::memory_order_release);

        ++shard.inserts;
        if (evicted) {
            ++shard.evictions;
        }
        if (persistent || evictedPersistent) {
            dirty_.store(true, std::memory_order_release);
        }
    }

    bool Invalidate(uint64_t key) noexcept
    {
        const size_t setGlobalIdx = SetIndexForKey(key);
        Shard& shard = shards_[setGlobalIdx / kSetsPerShard];
        Set& set = shard.sets[setGlobalIdx % kSetsPerShard];

        SrwExclusiveLock lock(shard.mutex);
        const uint8_t curPersistMask = set.persistMask.load(std::memory_order_relaxed);
        for (size_t w = 0u; w < kWays; ++w) {
            const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
            if ((p >> 32u) != 0ull && set.ways[w].key.load(std::memory_order_relaxed) == key) {
                const uint8_t bit = static_cast<uint8_t>(1u << w);
                const bool wasPersistent = (curPersistMask & bit) != 0u;
                const uint32_t s = set.seq.load(std::memory_order_relaxed);
                set.seq.store(s + 1u, std::memory_order_release);
                set.ways[w].packed.store(0ull, std::memory_order_relaxed);
                set.ways[w].key.store(0ull, std::memory_order_relaxed);
                set.persistMask.store(
                    static_cast<uint8_t>(curPersistMask & static_cast<uint8_t>(~bit)), std::memory_order_relaxed);
                set.seq.store(s + 2u, std::memory_order_release);
                if (wasPersistent) {
                    dirty_.store(true, std::memory_order_release);
                }
                return true;
            }
        }
        return false;
    }

    void Clear() noexcept
    {
        for (size_t sIdx = 0u; sIdx < kShardCount; ++sIdx) {
            Shard& shard = shards_[sIdx];
            SrwExclusiveLock lock(shard.mutex);
            for (size_t i = 0u; i < kSetsPerShard; ++i) {
                Set& set = shard.sets[i];
                const uint32_t seq = set.seq.load(std::memory_order_relaxed);
                set.seq.store(seq + 1u, std::memory_order_release);
                for (size_t w = 0u; w < kWays; ++w) {
                    set.ways[w].key.store(0ull, std::memory_order_relaxed);
                    set.ways[w].packed.store(0ull, std::memory_order_relaxed);
                }
                set.persistMask.store(0u, std::memory_order_relaxed);
                set.nextVictim = 0u;
                set.seq.store(seq + 2u, std::memory_order_release);
            }
        }
        (void)BumpGeneration();
        dirty_.store(false, std::memory_order_release);
    }

    void ConfigureContext(
        const OptDecisionFingerprint& fp,
        const wchar_t* explicitPath = nullptr,
        bool enableDisk = true,
        bool autoFlushOnDestroy = true) noexcept
    {
        SrwExclusiveLock lock(diskMutex_);
        fingerprint_ = fp;
        diskEnabled_ = enableDisk && ResolveDiskPathLocked(explicitPath, diskPath_);
        autoFlushOnDestroy_.store(diskEnabled_ && autoFlushOnDestroy, std::memory_order_release);
    }

    bool InitializeForAdapter(
        LUID adapterLuid,
        uint64_t driverVersion,
        uint64_t configHash,
        const wchar_t* explicitPath = nullptr,
        bool autoFlushOnDestroy = true) noexcept
    {
        OptDecisionFingerprint fp{};
        fp.adapterLuid = PackAdapterLuid(adapterLuid);
        fp.driverVersion = driverVersion;
        fp.configHash = configHash;
        ConfigureContext(fp, explicitPath, true, autoFlushOnDestroy);
        return LoadFromDisk();
    }

    bool LoadFromDisk() noexcept
    {
        std::wstring path;
        OptDecisionFingerprint expectedFp{};
        {
            SrwExclusiveLock lock(diskMutex_);
            if (!diskEnabled_ || diskPath_.empty()) {
                return false;
            }
            path = diskPath_;
            expectedFp = fingerprint_;
        }

        HANDLE file = ::CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER fileSize{};
        const bool gotSize = ::GetFileSizeEx(file, &fileSize) != FALSE;
        if (!gotSize || fileSize.QuadPart < static_cast<LONGLONG>(sizeof(DiskHeader)) ||
            static_cast<uint64_t>(fileSize.QuadPart) > kMaxDiskFileBytes) {
            ::CloseHandle(file);
            diskInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        DiskHeader hdr{};
        if (!opt_cache_detail::ReadAllBytes(file, &hdr, sizeof(hdr))) {
            ::CloseHandle(file);
            diskInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        const uint64_t expectedBytes =
            static_cast<uint64_t>(sizeof(DiskHeader)) +
            static_cast<uint64_t>(hdr.entryCount) * static_cast<uint64_t>(sizeof(DiskEntry));
        if (hdr.magic != kDiskMagic ||
            hdr.formatVersion != kDiskFormatVersion ||
            hdr.adapterLuid != expectedFp.adapterLuid ||
            hdr.driverVersion != expectedFp.driverVersion ||
            hdr.configHash != expectedFp.configHash ||
            hdr.entryCount > kMaxEntries ||
            static_cast<uint64_t>(fileSize.QuadPart) != expectedBytes) {
            ::CloseHandle(file);
            diskInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        std::vector<DiskEntry> entries;
        try {
            entries.resize(hdr.entryCount);
        } catch (...) {
            ::CloseHandle(file);
            return false;
        }
        if (hdr.entryCount > 0u &&
            !opt_cache_detail::ReadAllBytes(file, entries.data(), entries.size() * sizeof(DiskEntry))) {
            ::CloseHandle(file);
            diskInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        ::CloseHandle(file);

        const uint32_t expectedChecksum = ComputeDiskChecksum(hdr, entries.data(), entries.size());
        if (expectedChecksum != hdr.payloadChecksum) {
            diskInvalidations_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }

        for (const DiskEntry& e : entries) {
            if (e.generation != 0u) {
                PutLoadedEntry(e.key, e.decision, e.generation);
            }
        }
        dirty_.store(false, std::memory_order_release);
        diskLoads_.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    bool SaveToDisk(bool force = false) noexcept
    {
        if (!force && !dirty_.load(std::memory_order_acquire)) {
            return true;
        }

        std::wstring path;
        OptDecisionFingerprint fp{};
        {
            SrwExclusiveLock lock(diskMutex_);
            if (!diskEnabled_ || diskPath_.empty()) {
                return false;
            }
            path = diskPath_;
            fp = fingerprint_;
        }

        std::vector<DiskEntry> entries;
        try {
            entries.reserve(256u);
            for (size_t sIdx = 0u; sIdx < kShardCount; ++sIdx) {
                Shard& shard = shards_[sIdx];
                SrwSharedLock lock(shard.mutex);
                for (size_t i = 0u; i < kSetsPerShard; ++i) {
                    const Set& set = shard.sets[i];
                    const uint8_t pMask = set.persistMask.load(std::memory_order_relaxed);
                    if (pMask == 0u) {
                        continue;
                    }
                    for (size_t w = 0u; w < kWays; ++w) {
                        if ((pMask & static_cast<uint8_t>(1u << w)) == 0u) {
                            continue;
                        }
                        const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
                        const uint32_t gen = static_cast<uint32_t>(p >> 32u);
                        if (gen == 0u) {
                            continue;
                        }
                        DiskEntry de{};
                        de.key = set.ways[w].key.load(std::memory_order_relaxed);
                        de.decision = static_cast<uint32_t>(p & 0xFFFFFFFFull);
                        de.generation = gen;
                        entries.push_back(de);
                    }
                }
            }
        } catch (...) {
            return false;
        }

        if (!opt_cache_detail::EnsureParentDirectoryExists(path)) {
            return false;
        }

        DiskHeader hdr{};
        hdr.magic = kDiskMagic;
        hdr.formatVersion = kDiskFormatVersion;
        hdr.adapterLuid = fp.adapterLuid;
        hdr.driverVersion = fp.driverVersion;
        hdr.configHash = fp.configHash;
        hdr.entryCount = static_cast<uint32_t>(entries.size());
        hdr.payloadChecksum = ComputeDiskChecksum(hdr, entries.data(), entries.size());

        std::wstring tmpPath;
        try {
            const DWORD pid = ::GetCurrentProcessId();
            const DWORD tid = ::GetCurrentThreadId();
            const uint64_t seq = saveTempSeq_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            wchar_t suffix[96]{};
            std::swprintf(suffix, std::size(suffix), L".%lu.%lu.%llu.tmp",
                          static_cast<unsigned long>(pid),
                          static_cast<unsigned long>(tid),
                          static_cast<unsigned long long>(seq));
            tmpPath = path + suffix;
        } catch (...) {
            return false;
        }

        HANDLE file = ::CreateFileW(
            tmpPath.c_str(),
            GENERIC_WRITE,
            0u,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return false;
        }

        bool writeOk = opt_cache_detail::WriteAllBytes(file, &hdr, sizeof(hdr));
        if (writeOk && !entries.empty()) {
            writeOk = opt_cache_detail::WriteAllBytes(
                file, entries.data(), entries.size() * sizeof(DiskEntry));
        }
        const bool closeOk = (::CloseHandle(file) != FALSE);
        if (!writeOk || !closeOk) {
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }

        if (!::MoveFileExW(
                tmpPath.c_str(),
                path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }

        dirty_.store(false, std::memory_order_release);
        diskSaves_.fetch_add(1ull, std::memory_order_relaxed);
        return true;
    }

    bool FlushIfDirty() noexcept
    {
        return SaveToDisk(false);
    }

    Stats GetStats() const noexcept
    {
        Stats stats{};
        for (size_t sIdx = 0u; sIdx < kShardCount; ++sIdx) {
            const Shard& shard = shards_[sIdx];
            SrwSharedLock lock(shard.mutex);
            stats.inserts += shard.inserts;
            stats.updates += shard.updates;
            stats.evictions += shard.evictions;
            for (size_t i = 0u; i < kSetsPerShard; ++i) {
                const Set& set = shard.sets[i];
                const uint8_t pMask = set.persistMask.load(std::memory_order_relaxed);
                for (size_t w = 0u; w < kWays; ++w) {
                    const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
                    if ((p >> 32u) != 0ull) {
                        ++stats.activeEntries;
                        if ((pMask & static_cast<uint8_t>(1u << w)) != 0u) {
                            ++stats.persistentEntries;
                        }
                    }
                }
            }
        }
        stats.diskLoads = diskLoads_.load(std::memory_order_relaxed);
        stats.diskSaves = diskSaves_.load(std::memory_order_relaxed);
        stats.diskInvalidations = diskInvalidations_.load(std::memory_order_relaxed);
        stats.dirty = dirty_.load(std::memory_order_acquire);
        return stats;
    }

private:
    struct DiskHeader {
        uint32_t magic = 0u;
        uint32_t formatVersion = 0u;
        uint64_t adapterLuid = 0ull;
        uint64_t driverVersion = 0ull;
        uint64_t configHash = 0ull;
        uint32_t entryCount = 0u;
        uint32_t payloadChecksum = 0u;
    };
    static_assert(sizeof(DiskHeader) == 40u, "DiskHeader must stay compact and packed");

    struct DiskEntry {
        uint64_t key = 0ull;
        uint32_t decision = 0u;
        uint32_t generation = 0u;
    };
    static_assert(sizeof(DiskEntry) == 16u, "DiskEntry must stay 16 bytes");

    struct Way {
        std::atomic<uint64_t> key{0ull};
        std::atomic<uint64_t> packed{0ull};
    };

    struct Set {
        std::atomic<uint32_t> seq{0u};
        uint8_t nextVictim = 0u;
        std::atomic<uint8_t> persistMask{0u};
        std::array<Way, kWays> ways{};
    };

    struct alignas(64) Shard {
        mutable SRWLOCK mutex = SRWLOCK_INIT;
        uint64_t inserts = 0ull;
        uint64_t updates = 0ull;
        uint64_t evictions = 0ull;
        std::array<Set, kSetsPerShard> sets{};
    };

    class SrwSharedLock {
    public:
        explicit SrwSharedLock(SRWLOCK& lock) noexcept : lock_(lock) { ::AcquireSRWLockShared(&lock_); }
        ~SrwSharedLock() noexcept { ::ReleaseSRWLockShared(&lock_); }
        SrwSharedLock(const SrwSharedLock&) = delete;
        SrwSharedLock& operator=(const SrwSharedLock&) = delete;
    private:
        SRWLOCK& lock_;
    };

    class SrwExclusiveLock {
    public:
        explicit SrwExclusiveLock(SRWLOCK& lock) noexcept : lock_(lock) { ::AcquireSRWLockExclusive(&lock_); }
        ~SrwExclusiveLock() noexcept { ::ReleaseSRWLockExclusive(&lock_); }
        SrwExclusiveLock(const SrwExclusiveLock&) = delete;
        SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
    private:
        SRWLOCK& lock_;
    };

    bool TryGetInternal(
        uint64_t key,
        uint32_t& outDecision,
        uint32_t* outGeneration,
        bool* outPersistent) const noexcept
    {
        const size_t setGlobalIdx = SetIndexForKey(key);
        const Shard& shard = shards_[setGlobalIdx / kSetsPerShard];
        const Set& set = shard.sets[setGlobalIdx % kSetsPerShard];

        for (int attempt = 0; attempt < 8; ++attempt) {
            const uint32_t s1 = set.seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                ::YieldProcessor();
                continue;
            }
            bool found = false;
            uint64_t foundPacked = 0ull;
            bool foundPersist = false;
            const uint8_t pMask = set.persistMask.load(std::memory_order_relaxed);
            for (size_t w = 0u; w < kWays; ++w) {
                const uint64_t k = set.ways[w].key.load(std::memory_order_relaxed);
                const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
                if (k == key && (p >> 32u) != 0ull) {
                    found = true;
                    foundPacked = p;
                    foundPersist = (pMask & static_cast<uint8_t>(1u << w)) != 0u;
                    break;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t s2 = set.seq.load(std::memory_order_relaxed);
            if (s1 == s2) {
                if (!found) {
                    return false;
                }
                outDecision = static_cast<uint32_t>(foundPacked & 0xFFFFFFFFull);
                if (outGeneration) {
                    *outGeneration = static_cast<uint32_t>(foundPacked >> 32u);
                }
                if (outPersistent) {
                    *outPersistent = foundPersist;
                }
                return true;
            }
        }
        return false;
    }

    static inline uint64_t PackValue(uint32_t decision, uint32_t generation) noexcept
    {
        return static_cast<uint64_t>(decision) | (static_cast<uint64_t>(generation) << 32u);
    }

    static inline size_t SetIndexForKey(uint64_t key) noexcept
    {
        const uint64_t mixed = key ^ (key >> 33u);
        return static_cast<size_t>((mixed * 0x9E3779B97F4A7C15ull) >> 54u) & (kNumSets - 1u);
    }

    static uint32_t ComputeDiskChecksum(
        const DiskHeader& hdr,
        const DiskEntry* entries,
        size_t entryCount) noexcept
    {
        DiskHeader zeroed = hdr;
        zeroed.payloadChecksum = 0u;
        uint32_t h = opt_cache_detail::ComputeChecksum32(&zeroed, sizeof(zeroed));
        if (entries && entryCount > 0u) {
            h = opt_cache_detail::ComputeChecksum32(entries, entryCount * sizeof(DiskEntry), h);
        }
        return h;
    }

    void PutLoadedEntry(uint64_t key, uint32_t decision, uint32_t generation) noexcept
    {
        const size_t setGlobalIdx = SetIndexForKey(key);
        Shard& shard = shards_[setGlobalIdx / kSetsPerShard];
        Set& set = shard.sets[setGlobalIdx % kSetsPerShard];
        const uint64_t packed = PackValue(decision, generation);

        SrwExclusiveLock lock(shard.mutex);
        size_t victim = kWays;
        for (size_t w = 0u; w < kWays; ++w) {
            const uint64_t p = set.ways[w].packed.load(std::memory_order_relaxed);
            if ((p >> 32u) == 0ull || set.ways[w].key.load(std::memory_order_relaxed) == key) {
                victim = w;
                break;
            }
        }
        if (victim == kWays) {
            victim = static_cast<size_t>(set.nextVictim & (kWays - 1u));
            set.nextVictim = static_cast<uint8_t>((victim + 1u) & (kWays - 1u));
        }
        const uint32_t s = set.seq.load(std::memory_order_relaxed);
        set.seq.store(s + 1u, std::memory_order_release);
        set.ways[victim].key.store(key, std::memory_order_relaxed);
        set.ways[victim].packed.store(packed, std::memory_order_relaxed);
        const uint8_t curMask = set.persistMask.load(std::memory_order_relaxed);
        set.persistMask.store(static_cast<uint8_t>(curMask | static_cast<uint8_t>(1u << victim)), std::memory_order_relaxed);
        set.seq.store(s + 2u, std::memory_order_release);
    }

    static bool ResolveDiskPathLocked(const wchar_t* explicitPath, std::wstring& outPath) noexcept
    {
        outPath.clear();
        std::wstring disableVal;
        if (opt_cache_detail::ReadEnvWide(L"PC_COMPAT_OPT_CACHE_DISABLE", disableVal) &&
            disableVal == L"1") {
            return false;
        }
        if (explicitPath && explicitPath[0] != L'\0') {
            if (opt_cache_detail::IsDisableToken(explicitPath)) {
                return false;
            }
            try {
                outPath = explicitPath;
                return true;
            } catch (...) {
                return false;
            }
        }

        std::wstring envPath;
        if (opt_cache_detail::ReadEnvWide(L"PC_COMPAT_OPT_CACHE_PATH", envPath)) {
            if (opt_cache_detail::IsDisableToken(envPath.c_str())) {
                return false;
            }
            outPath = std::move(envPath);
            return true;
        }

        auto appendFileName = [](std::wstring& dir, const wchar_t* fileName) noexcept -> bool {
            try {
                if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') {
                    dir.push_back(L'\\');
                }
                dir.append(fileName);
                return true;
            } catch (...) {
                return false;
            }
        };

        std::wstring cacheDir;
        if (opt_cache_detail::ReadEnvWide(L"PC_COMPAT_OPT_CACHE_DIR", cacheDir) ||
            opt_cache_detail::ReadEnvWide(L"PC_COMPAT_D3D12_PSO_CACHE_DIR", cacheDir) ||
            opt_cache_detail::ReadEnvWide(L"PC_COMPAT_D3D12_SHADER_CACHE_DIR", cacheDir)) {
            if (appendFileName(cacheDir, L"scarlett_opt_decisions.bin")) {
                outPath = std::move(cacheDir);
                return true;
            }
            return false;
        }

        if (opt_cache_detail::ReadEnvWide(L"LOCALAPPDATA", cacheDir)) {
            if (appendFileName(cacheDir, L"pc_compat\\scarlett_opt_decisions.bin")) {
                outPath = std::move(cacheDir);
                return true;
            }
        }
        if (opt_cache_detail::ReadEnvWide(L"TEMP", cacheDir)) {
            if (appendFileName(cacheDir, L"pc_compat_scarlett_opt_decisions.bin")) {
                outPath = std::move(cacheDir);
                return true;
            }
        }
        return false;
    }

    std::array<Shard, kShardCount> shards_{};
    alignas(64) std::atomic<uint32_t> globalGeneration_{1u};
    alignas(64) std::atomic<bool> dirty_{false};
    std::atomic<bool> autoFlushOnDestroy_{false};
    std::atomic<uint64_t> diskLoads_{0ull};
    std::atomic<uint64_t> diskSaves_{0ull};
    std::atomic<uint64_t> diskInvalidations_{0ull};
    std::atomic<uint64_t> saveTempSeq_{0ull};
    mutable SRWLOCK diskMutex_ = SRWLOCK_INIT;
    OptDecisionFingerprint fingerprint_{};
    std::wstring diskPath_;
    bool diskEnabled_ = false;
};
#pragma warning(pop)

} // namespace pc_compat::memory

namespace pc_compat {
using memory::MakeOptDecisionKey;
using memory::OptDecisionCache;
using memory::OptDecisionDomain;
using memory::OptDecisionFingerprint;
using memory::PackAdapterLuid;
} // namespace pc_compat
