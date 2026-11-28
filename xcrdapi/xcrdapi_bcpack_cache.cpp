#include "xcrdapi_bcpack_cache.h"
#include "xcrdapi_internal.h"
#include "../debug_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
#include <intrin.h>
#include <memory>
#include <mutex>
#include <new>
#include <nmmintrin.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xcrdapi_internal {
namespace {

constexpr uint32_t kDataHeaderMagic    = 0x44434258u; // "XBCD"
constexpr uint32_t kIndexRecordMagic   = 0x49434258u; // "XBCI"
constexpr uint16_t kIndexFormatVersion = 1u;

constexpr size_t kMaxPendingWriteItems = 64u;
constexpr size_t kMaxPendingWriteBytes = 64u * 1024u * 1024u; // 64 MiB bounded async queue
constexpr size_t kIndexShardCount      = 64u;
constexpr size_t kIndexShardMask       = kIndexShardCount - 1u;

struct DiskDataHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t payloadSize;
    uint32_t payloadCrc32c;
    uint64_t keyHashLo;
    uint64_t keyHashHi;
};
static_assert(sizeof(DiskDataHeader) == 32u, "DiskDataHeader must be 32 bytes");

struct DiskIndexRecord {
    uint32_t magic;
    uint16_t formatVersion;
    uint16_t decoderVersion;
    uint64_t keyHashLo;
    uint64_t keyHashHi;
    uint64_t archiveBasenameHash;
    uint64_t fileOffset;
    uint64_t fileSize;
    uint64_t fileMtime;
    uint64_t payloadOffset;
    uint32_t srcSize;
    uint32_t dstSize;
    uint32_t intermediateSize;
    uint32_t payloadCrc32c;
    uint32_t decodeUs;
    uint8_t  bcpackMode;
    uint8_t  flags;
    uint16_t reserved;
    uint32_t reserved2;
    uint32_t recordCrc32c;
};
static_assert(sizeof(DiskIndexRecord) == 96u, "DiskIndexRecord must be 96 bytes");

struct KeyFingerprint128 {
    uint64_t lo;
    uint64_t hi;
};

inline uint64_t Mix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31u);
}

KeyFingerprint128 ComputeKeyFingerprint(const BcPackCacheKey& k) noexcept {
    uint64_t h1 = 0xCBF29CE484222325ULL;
    uint64_t h2 = 0x84222325CBF29CE4ULL;
    auto feed = [&](uint64_t v) noexcept {
        h1 = Mix64(h1 ^ v);
        h2 = Mix64(h2 + v * 0x9E3779B97F4A7C15ULL);
    };
    feed(k.archiveBasenameHash);
    feed(k.fileOffset);
    feed(k.fileSize);
    feed(k.fileMtime);
    feed((static_cast<uint64_t>(k.srcSize) << 32u) | static_cast<uint64_t>(k.dstSize));
    feed((static_cast<uint64_t>(k.intermediateSize) << 32u) |
         (static_cast<uint64_t>(k.decoderVersion) << 16u) |
         (static_cast<uint64_t>(k.bcpackMode) << 8u) |
         static_cast<uint64_t>(k.flags));
    return KeyFingerprint128{h1, h2};
}

struct BcPackCacheKeyHash {
    size_t operator()(const BcPackCacheKey& k) const noexcept {
        return static_cast<size_t>(ComputeKeyFingerprint(k).lo);
    }
};

// Runtime CPUID check for SSE4.2 hardware CRC32C (_mm_crc32_u64).
bool HasSse42() noexcept {
    static const bool s_hasSse42 = []() noexcept {
        int regs[4]{};
        __cpuid(regs, 1);
        return (regs[2] & (1 << 20)) != 0;
    }();
    return s_hasSse42;
}

const std::array<uint32_t, 256>& GetCrc32cScalarTable() noexcept {
    static const std::array<uint32_t, 256> s_tbl = []() noexcept {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0u; i < 256u; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0x82F63B78u ^ (c >> 1u)) : (c >> 1u);
            }
            t[i] = c;
        }
        return t;
    }();
    return s_tbl;
}

struct Crc32cShiftTables {
    uint32_t shift1024[4][256];
    uint32_t shift2048[4][256];
};

uint32_t Crc32cGf2MatVec(const uint32_t mat[32], uint32_t vec) noexcept {
    uint32_t sum = 0u;
    for (uint32_t i = 0u; vec != 0u && i < 32u; ++i, vec >>= 1u) {
        if ((vec & 1u) != 0u) {
            sum ^= mat[i];
        }
    }
    return sum;
}

void Crc32cGf2MatSquare(uint32_t dst[32], const uint32_t src[32]) noexcept {
    for (uint32_t i = 0u; i < 32u; ++i) {
        dst[i] = Crc32cGf2MatVec(src, src[i]);
    }
}

const Crc32cShiftTables& GetCrc32cShiftTables() noexcept {
    static const Crc32cShiftTables s_tables = []() noexcept {
        Crc32cShiftTables out{};
        uint32_t odd[32]{};
        uint32_t even[32]{};
        odd[0] = 0x82F63B78u; // reflected CRC32C polynomial
        for (uint32_t i = 1u; i < 32u; ++i) {
            odd[i] = 1u << (i - 1u);
        }
        // Square 3 times -> 8 zero bits (1 byte); then 10 more times -> 1024 zero bytes.
        Crc32cGf2MatSquare(even, odd);  // 2 bits
        Crc32cGf2MatSquare(odd, even);  // 4 bits
        Crc32cGf2MatSquare(even, odd);  // 8 bits (1 byte)
        // Even holds 1 byte; 10 squarings -> 1024 bytes (even -> odd -> even ... 10 steps -> even).
        for (int s = 0; s < 5; ++s) {
            Crc32cGf2MatSquare(odd, even);
            Crc32cGf2MatSquare(even, odd);
        }
        // Now even = shift by 1024 zero bytes, odd = shift by 2048 zero bytes.
        Crc32cGf2MatSquare(odd, even);

        for (uint32_t bytePos = 0u; bytePos < 4u; ++bytePos) {
            const uint32_t shift = bytePos * 8u;
            for (uint32_t b = 0u; b < 256u; ++b) {
                const uint32_t v = b << shift;
                out.shift1024[bytePos][b] = Crc32cGf2MatVec(even, v);
                out.shift2048[bytePos][b] = Crc32cGf2MatVec(odd, v);
            }
        }
        return out;
    }();
    return s_tables;
}

inline uint32_t ApplyCrc32cShift(uint32_t crc, const uint32_t tbl[4][256]) noexcept {
    return tbl[0][crc & 0xFFu] ^
           tbl[1][(crc >> 8u) & 0xFFu] ^
           tbl[2][(crc >> 16u) & 0xFFu] ^
           tbl[3][crc >> 24u];
}

__declspec(noinline) uint32_t ComputeCrc32cHw(const uint8_t* data, size_t len) noexcept {
    uint64_t crc = 0xFFFFFFFFULL;
    size_t i = 0u;
    constexpr size_t kStripe = 1024u;
    constexpr size_t kBlock3 = kStripe * 3u;
    if (len >= kBlock3) {
        const Crc32cShiftTables& shiftTbl = GetCrc32cShiftTables();
        while (i + kBlock3 <= len) {
            const uint8_t* p0 = data + i;
            const uint8_t* p1 = p0 + kStripe;
            const uint8_t* p2 = p1 + kStripe;
            uint64_t c0 = crc;
            uint64_t c1 = 0ULL;
            uint64_t c2 = 0ULL;
            for (size_t off = 0u; off < kStripe; off += 8u) {
                uint64_t w0 = 0ULL;
                uint64_t w1 = 0ULL;
                uint64_t w2 = 0ULL;
                std::memcpy(&w0, p0 + off, 8u);
                std::memcpy(&w1, p1 + off, 8u);
                std::memcpy(&w2, p2 + off, 8u);
                c0 = _mm_crc32_u64(c0, w0);
                c1 = _mm_crc32_u64(c1, w1);
                c2 = _mm_crc32_u64(c2, w2);
            }
            crc = static_cast<uint64_t>(
                ApplyCrc32cShift(static_cast<uint32_t>(c0), shiftTbl.shift2048) ^
                ApplyCrc32cShift(static_cast<uint32_t>(c1), shiftTbl.shift1024) ^
                static_cast<uint32_t>(c2));
            i += kBlock3;
        }
    }
    while (i + 8u <= len) {
        uint64_t w = 0ULL;
        std::memcpy(&w, data + i, 8u);
        crc = _mm_crc32_u64(crc, w);
        i += 8u;
    }
    while (i < len) {
        crc = _mm_crc32_u8(static_cast<uint32_t>(crc), data[i]);
        ++i;
    }
    return static_cast<uint32_t>(crc ^ 0xFFFFFFFFULL);
}

uint32_t ComputeCrc32cScalar(const uint8_t* data, size_t len) noexcept {
    const auto& tbl = GetCrc32cScalarTable();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < len; ++i) {
        crc = tbl[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
    }
    return crc ^ 0xFFFFFFFFu;
}

uint32_t ComputeCrc32c(const uint8_t* data, size_t len) noexcept {
    if (!data || len == 0u) {
        return 0u;
    }
    return HasSse42() ? ComputeCrc32cHw(data, len) : ComputeCrc32cScalar(data, len);
}

bool TryComputeCrc32cSEH(const uint8_t* data, size_t len, uint32_t* outCrc) noexcept {
    __try {
        *outCrc = ComputeCrc32c(data, len);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ||
                GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool IsReadAccessError(DWORD err) noexcept {
    return err == ERROR_NOACCESS ||
           err == ERROR_INVALID_USER_BUFFER ||
           err == ERROR_PARTIAL_COPY;
}

bool WriteAllToHandle(HANDLE h, const void* buf, size_t bytes) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    size_t writtenTotal = 0u;
    while (writtenTotal < bytes) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - writtenTotal, 0x40000000u));
        DWORD written = 0u;
        if (!WriteFile(h, p + writtenTotal, chunk, &written, nullptr) || written == 0u) {
            return false;
        }
        writtenTotal += written;
    }
    return true;
}

bool EnsureDirectoryRecursiveW(const std::wstring& dirPath) noexcept {
    if (dirPath.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(dirPath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    }
    const size_t sep = dirPath.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep > 2u) {
        if (!EnsureDirectoryRecursiveW(dirPath.substr(0u, sep))) {
            return false;
        }
    }
    if (CreateDirectoryW(dirPath.c_str(), nullptr)) {
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        const DWORD a2 = GetFileAttributesW(dirPath.c_str());
        return a2 != INVALID_FILE_ATTRIBUTES && (a2 & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    }
    return false;
}

std::wstring GetCurrentModuleDirectoryW() noexcept {
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&GetCurrentModuleDirectoryW),
            &hMod) ||
        !hMod) {
        return std::wstring();
    }
    wchar_t buf[MAX_PATH * 2u]{};
    const DWORD len = GetModuleFileNameW(hMod, buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (len == 0u || len >= ARRAYSIZE(buf)) {
        return std::wstring();
    }
    std::wstring path(buf, len);
    const size_t sep = path.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return std::wstring();
    }
    path.resize(sep);
    return path;
}

bool LooksLikeReadOnlyGameRoot(const std::wstring& dir) noexcept {
    if (dir.empty()) {
        return true;
    }
    // Never write into a read-only GDK title package root.
    const std::wstring gdkConfig = dir + L"\\MicrosoftGame.Config";
    if (GetFileAttributesW(gdkConfig.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    const std::wstring appxManifest = dir + L"\\appxmanifest.xml";
    return GetFileAttributesW(appxManifest.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ResolveCacheConfig(std::wstring& outDir, uint64_t& outMaxBytes) noexcept {
    outDir.clear();
    outMaxBytes = BcPackDiskCache::kDefaultMaxCacheBytes;

    const DWORD savedErr = GetLastError();
    wchar_t toggleBuf[16]{};
    const DWORD toggleLen = GetEnvironmentVariableW(
        L"PC_COMPAT_XCRDAPI_BCPACK_CACHE", toggleBuf, static_cast<DWORD>(ARRAYSIZE(toggleBuf)));
    if (toggleLen == 1u && toggleBuf[0] == L'0') {
        SetLastError(savedErr);
        return false;
    }

    wchar_t dirBuf[MAX_PATH * 2u]{};
    const DWORD dirLen = GetEnvironmentVariableW(
        L"PC_COMPAT_XCRDAPI_BCPACK_CACHE_DIR", dirBuf, static_cast<DWORD>(ARRAYSIZE(dirBuf)));
    if (dirLen > 0u && dirLen < ARRAYSIZE(dirBuf)) {
        outDir.assign(dirBuf, dirLen);
    } else {
        const std::wstring dllDir = GetCurrentModuleDirectoryW();
        if (dllDir.empty()) {
            SetLastError(savedErr);
            return false;
        }
        const std::wstring rawDefault = dllDir + L"\\..\\cache\\bcpack_v1";
        wchar_t normBuf[MAX_PATH * 2u]{};
        const DWORD normLen = GetFullPathNameW(
            rawDefault.c_str(), static_cast<DWORD>(ARRAYSIZE(normBuf)), normBuf, nullptr);
        if (normLen == 0u || normLen >= ARRAYSIZE(normBuf)) {
            SetLastError(savedErr);
            return false;
        }
        outDir.assign(normBuf, normLen);
    }

    while (outDir.size() > 3u && (outDir.back() == L'\\' || outDir.back() == L'/')) {
        outDir.pop_back();
    }

    char capBuf[64]{};
    const DWORD bytesLen = GetEnvironmentVariableA(
        "PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_BYTES", capBuf, static_cast<DWORD>(sizeof(capBuf)));
    if (bytesLen > 0u && bytesLen < sizeof(capBuf)) {
        char* endPtr = nullptr;
        const unsigned long long parsed = std::strtoull(capBuf, &endPtr, 10);
        if (endPtr != capBuf && *endPtr == '\0' && parsed > 0ULL) {
            outMaxBytes = static_cast<uint64_t>(parsed);
        }
    } else {
        const DWORD mbLen = GetEnvironmentVariableA(
            "PC_COMPAT_XCRDAPI_BCPACK_CACHE_MAX_MB", capBuf, static_cast<DWORD>(sizeof(capBuf)));
        if (mbLen > 0u && mbLen < sizeof(capBuf)) {
            char* endPtr = nullptr;
            const unsigned long long parsedMb = std::strtoull(capBuf, &endPtr, 10);
            if (endPtr != capBuf && *endPtr == '\0' && parsedMb > 0ULL) {
                outMaxBytes = static_cast<uint64_t>(parsedMb) * 1024ULL * 1024ULL;
            }
        }
    }

    SetLastError(savedErr);
    return !outDir.empty() && !LooksLikeReadOnlyGameRoot(outDir);
}

struct CacheEntry {
    uint64_t payloadOffset = 0ULL;
    uint32_t payloadSize   = 0u;
    uint32_t payloadCrc32c = 0u;
    uint32_t decodeUs      = 0u;
};

struct PendingWriteItem {
    BcPackCacheKey             key{};
    KeyFingerprint128          fp{};
    std::unique_ptr<uint8_t[]> data;
    uint32_t                   size     = 0u;
    uint32_t                   decodeUs = 0u;
};

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) IndexShard {
    mutable SRWLOCK lock{};
    std::unordered_map<BcPackCacheKey, CacheEntry, BcPackCacheKeyHash> map;
};
#pragma warning(pop)

class BcPackDiskCacheImpl {
public:
    BcPackDiskCacheImpl() noexcept {
        for (IndexShard& shard : m_shards) {
            InitializeSRWLock(&shard.lock);
        }
    }

    void OnPoolAcquire() noexcept {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        ++m_poolRefs;
        if (m_poolRefs == 1u) {
            OpenLocked();
        }
    }

    void OnPoolRelease() noexcept {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_poolRefs == 0u) {
            return;
        }
        --m_poolRefs;
        if (m_poolRefs == 0u) {
            CloseLocked();
        }
    }

    bool IsEnabled() const noexcept {
        return m_enabled.load(std::memory_order_acquire);
    }

    bool TryReadHit(
        const BcPackCacheKey& key,
        uint8_t* dst,
        UINT32 dstSize,
        HANDLE overlapEvent,
        bool* outAccessError) noexcept {
        if (outAccessError) {
            *outAccessError = false;
        }
        if (!m_enabled.load(std::memory_order_acquire) || !dst || dstSize == 0u) {
            return false;
        }

        if (m_entryCount.load(std::memory_order_acquire) == 0ULL) {
            m_misses.fetch_add(1u, std::memory_order_relaxed);
            MaybeLogTelemetry(false);
            return false;
        }

        const KeyFingerprint128 fp = ComputeKeyFingerprint(key);
        IndexShard& shard = m_shards[static_cast<size_t>(fp.lo) & kIndexShardMask];
        CacheEntry entry{};
        bool found = false;
        AcquireSRWLockShared(&shard.lock);
        const auto it = shard.map.find(key);
        if (it != shard.map.end()) {
            entry = it->second;
            found = true;
        }
        ReleaseSRWLockShared(&shard.lock);

        if (!found || entry.payloadSize != dstSize) {
            m_misses.fetch_add(1u, std::memory_order_relaxed);
            MaybeLogTelemetry(false);
            return false;
        }

        const HANDLE hRead = m_dataReadHandle;
        if (hRead == INVALID_HANDLE_VALUE) {
            m_misses.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }

        if (!overlapEvent) {
            overlapEvent = GetThreadLocalScratch().ioEvent;
            if (!overlapEvent) {
                m_misses.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
        }

        UINT32 totalRead = 0u;
        UINT64 curOffset = entry.payloadOffset;
        while (totalRead < dstSize) {
            OVERLAPPED ov{};
            ov.Offset     = static_cast<DWORD>(curOffset & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOffset >> 32u);
            ov.hEvent     = overlapEvent;

            const DWORD toRead = static_cast<DWORD>((std::min<UINT32>)(dstSize - totalRead, 0x40000000u));
            DWORD bytesRead = 0u;
            const BOOL ok = ReadFile(hRead, dst + totalRead, toRead, &bytesRead, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    if (!GetOverlappedResult(hRead, &ov, &bytesRead, TRUE)) {
                        const DWORD ovErr = GetLastError();
                        if (outAccessError && IsReadAccessError(ovErr)) {
                            *outAccessError = true;
                        }
                        m_misses.fetch_add(1u, std::memory_order_relaxed);
                        return false;
                    }
                } else {
                    if (outAccessError && IsReadAccessError(err)) {
                        *outAccessError = true;
                    }
                    m_misses.fetch_add(1u, std::memory_order_relaxed);
                    return false;
                }
            }
            if (bytesRead == 0u) {
                m_misses.fetch_add(1u, std::memory_order_relaxed);
                return false;
            }
            totalRead += bytesRead;
            curOffset += bytesRead;
        }

        uint32_t actualCrc = 0u;
        if (!TryComputeCrc32cSEH(dst, static_cast<size_t>(dstSize), &actualCrc)) {
            if (outAccessError) {
                *outAccessError = true;
            }
            m_misses.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        if (actualCrc != entry.payloadCrc32c) {
            m_misses.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }

        m_hits.fetch_add(1u, std::memory_order_relaxed);
        m_hitBytes.fetch_add(dstSize, std::memory_order_relaxed);
        m_savedUs.fetch_add(entry.decodeUs, std::memory_order_relaxed);
        MaybeLogTelemetry(false);
        return true;
    }

    void EnqueueWrite(
        const BcPackCacheKey& key,
        const uint8_t* src,
        UINT32 srcSize,
        uint64_t decodeElapsedUs) noexcept {
        if (!m_enabled.load(std::memory_order_acquire) ||
            m_capReached.load(std::memory_order_relaxed) ||
            !src || srcSize == 0u) {
            return;
        }
        if (static_cast<uint64_t>(srcSize) + sizeof(DiskDataHeader) > m_maxCacheBytes) {
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        // Fast lock-free pre-check before allocating and copying up to 4 MiB.
        if (m_pendingItemCount.load(std::memory_order_relaxed) >= kMaxPendingWriteItems ||
            m_pendingByteCount.load(std::memory_order_relaxed) + static_cast<size_t>(srcSize) > kMaxPendingWriteBytes) {
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        const KeyFingerprint128 fp = ComputeKeyFingerprint(key);
        IndexShard& shard = m_shards[static_cast<size_t>(fp.lo) & kIndexShardMask];
        bool alreadyIndexed = false;
        AcquireSRWLockShared(&shard.lock);
        alreadyIndexed = (shard.map.find(key) != shard.map.end());
        ReleaseSRWLockShared(&shard.lock);
        if (alreadyIndexed) {
            return;
        }

        std::unique_ptr<uint8_t[]> copyBuf(new (std::nothrow) uint8_t[srcSize]);
        if (!copyBuf) {
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        DWORD copyExc = 0u;
        if (!TrySafeMemcpyToDest(copyBuf.get(), src, static_cast<size_t>(srcSize), &copyExc)) {
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        PendingWriteItem item{};
        item.key      = key;
        item.fp       = fp;
        item.data     = std::move(copyBuf);
        item.size     = srcSize;
        item.decodeUs = (decodeElapsedUs > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(decodeElapsedUs);

        {
            std::lock_guard<std::mutex> lock(m_writeMutex);
            if (m_stopping ||
                m_pendingItems.size() >= kMaxPendingWriteItems ||
                m_pendingBytes + static_cast<size_t>(srcSize) > kMaxPendingWriteBytes) {
                m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            if (m_inFlightKeys.find(key) != m_inFlightKeys.end()) {
                return;
            }
            try {
                m_inFlightKeys.insert(key);
                m_pendingItems.push_back(std::move(item));
                m_pendingBytes += static_cast<size_t>(srcSize);
                m_pendingItemCount.store(m_pendingItems.size(), std::memory_order_relaxed);
                m_pendingByteCount.store(m_pendingBytes, std::memory_order_relaxed);
            } catch (...) {
                m_inFlightKeys.erase(key);
                m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        }
        m_writeCv.notify_one();
    }

    BcPackCacheStatsSnapshot GetStatsSnapshot() const noexcept {
        BcPackCacheStatsSnapshot snap{};
        snap.hits       = m_hits.load(std::memory_order_relaxed);
        snap.misses     = m_misses.load(std::memory_order_relaxed);
        snap.hitBytes   = m_hitBytes.load(std::memory_order_relaxed);
        snap.savedUs    = m_savedUs.load(std::memory_order_relaxed);
        snap.writes     = m_writes.load(std::memory_order_relaxed);
        snap.writeDrops = m_writeDrops.load(std::memory_order_relaxed);
        snap.dataBytes  = m_currentDataBytes.load(std::memory_order_relaxed);
        snap.entryCount = m_entryCount.load(std::memory_order_acquire);
        return snap;
    }

private:
    void MaybeLogTelemetry(bool force) noexcept {
        if (!pc_compat::TraceEnabled()) {
            return;
        }
        if (!force) {
            const uint64_t n = m_telemetryCounter.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (!(n == 16u || n == 64u || (n % 256u) == 0u)) {
                return;
            }
        }
        const uint64_t hits     = m_hits.load(std::memory_order_relaxed);
        const uint64_t misses   = m_misses.load(std::memory_order_relaxed);
        const uint64_t hitBytes = m_hitBytes.load(std::memory_order_relaxed);
        const uint64_t savedUs  = m_savedUs.load(std::memory_order_relaxed);
        const uint64_t writes   = m_writes.load(std::memory_order_relaxed);
        if (force && hits == 0ULL && misses == 0ULL && writes == 0ULL) {
            return;
        }
        pc_compat::Trace(
            "[pc_compat][xcrdapi][bcpack_cache] hits=%llu misses=%llu hit_mib=%.2f saved_ms=%.1f writes=%llu",
            static_cast<unsigned long long>(hits),
            static_cast<unsigned long long>(misses),
            static_cast<double>(hitBytes) / (1024.0 * 1024.0),
            static_cast<double>(savedUs) / 1000.0,
            static_cast<unsigned long long>(writes));
    }

    void OpenLocked() noexcept {
        m_enabled.store(false, std::memory_order_release);
        m_capReached.store(false, std::memory_order_relaxed);
        m_hits.store(0ULL, std::memory_order_relaxed);
        m_misses.store(0ULL, std::memory_order_relaxed);
        m_hitBytes.store(0ULL, std::memory_order_relaxed);
        m_savedUs.store(0ULL, std::memory_order_relaxed);
        m_writes.store(0ULL, std::memory_order_relaxed);
        m_writeDrops.store(0ULL, std::memory_order_relaxed);
        m_currentDataBytes.store(0ULL, std::memory_order_relaxed);
        m_telemetryCounter.store(0ULL, std::memory_order_relaxed);
        m_dataWriteOffset = 0ULL;

        std::wstring cacheDir;
        uint64_t maxBytes = BcPackDiskCache::kDefaultMaxCacheBytes;
        if (!ResolveCacheConfig(cacheDir, maxBytes)) {
            return;
        }
        if (!EnsureDirectoryRecursiveW(cacheDir)) {
            pc_compat::Trace("[pc_compat][xcrdapi][bcpack_cache] disabled (unwritable dir=%ls)", cacheDir.c_str());
            return;
        }

        const std::wstring dataPath  = cacheDir + L"\\data.bin";
        const std::wstring indexPath = cacheDir + L"\\index.bin";

        HANDLE hDataWrite = CreateFileW(
            dataPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hDataWrite == INVALID_HANDLE_VALUE) {
            pc_compat::Trace("[pc_compat][xcrdapi][bcpack_cache] disabled (cannot open data.bin err=%lu)", GetLastError());
            return;
        }

        HANDLE hDataRead = CreateFileW(
            dataPath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS,
            nullptr);
        if (hDataRead == INVALID_HANDLE_VALUE) {
            CloseHandle(hDataWrite);
            pc_compat::Trace("[pc_compat][xcrdapi][bcpack_cache] disabled (cannot open data.bin reader err=%lu)", GetLastError());
            return;
        }

        HANDLE hIndex = CreateFileW(
            indexPath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (hIndex == INVALID_HANDLE_VALUE) {
            CloseHandle(hDataRead);
            CloseHandle(hDataWrite);
            pc_compat::Trace("[pc_compat][xcrdapi][bcpack_cache] disabled (cannot open index.bin err=%lu)", GetLastError());
            return;
        }

        LARGE_INTEGER dataSizeLi{};
        LARGE_INTEGER indexSizeLi{};
        if (!GetFileSizeEx(hDataWrite, &dataSizeLi) || dataSizeLi.QuadPart < 0 ||
            !GetFileSizeEx(hIndex, &indexSizeLi) || indexSizeLi.QuadPart < 0) {
            CloseHandle(hIndex);
            CloseHandle(hDataRead);
            CloseHandle(hDataWrite);
            return;
        }

        const uint64_t actualDataSize  = static_cast<uint64_t>(dataSizeLi.QuadPart);
        const uint64_t actualIndexSize = static_cast<uint64_t>(indexSizeLi.QuadPart);

        std::array<std::unordered_map<BcPackCacheKey, CacheEntry, BcPackCacheKeyHash>, kIndexShardCount> loadedShards;
        uint64_t validIndexBytes = 0ULL;
        uint64_t maxDataEnd      = 0ULL;

        if (actualIndexSize >= sizeof(DiskIndexRecord)) {
            constexpr size_t kScanBufRecords = 512u;
            std::vector<DiskIndexRecord> scanBuf;
            try {
                scanBuf.resize(kScanBufRecords);
                const size_t totalHint = static_cast<size_t>((std::min<uint64_t>)(
                    actualIndexSize / sizeof(DiskIndexRecord), 262144ULL));
                const size_t perShardHint = (totalHint + kIndexShardCount - 1u) / kIndexShardCount;
                if (perShardHint > 0u) {
                    for (auto& sm : loadedShards) {
                        sm.reserve(perShardHint);
                    }
                }
            } catch (...) {
                CloseHandle(hIndex);
                CloseHandle(hDataRead);
                CloseHandle(hDataWrite);
                return;
            }

            bool stopScan = false;
            while (!stopScan) {
                DWORD bytesRead = 0u;
                const DWORD toRead = static_cast<DWORD>(scanBuf.size() * sizeof(DiskIndexRecord));
                if (!ReadFile(hIndex, scanBuf.data(), toRead, &bytesRead, nullptr) || bytesRead < sizeof(DiskIndexRecord)) {
                    break;
                }
                const size_t recCount = static_cast<size_t>(bytesRead) / sizeof(DiskIndexRecord);
                for (size_t i = 0u; i < recCount; ++i) {
                    const DiskIndexRecord& rec = scanBuf[i];
                    if (rec.magic != kIndexRecordMagic ||
                        rec.formatVersion != kIndexFormatVersion ||
                        rec.decoderVersion != BcPackDiskCache::kDecoderVersion) {
                        stopScan = true;
                        break;
                    }
                    const uint32_t expectedRecCrc = ComputeCrc32c(
                        reinterpret_cast<const uint8_t*>(&rec),
                        sizeof(DiskIndexRecord) - sizeof(rec.recordCrc32c));
                    if (expectedRecCrc != rec.recordCrc32c) {
                        stopScan = true;
                        break;
                    }
                    if (rec.payloadOffset < sizeof(DiskDataHeader) ||
                        rec.dstSize == 0u ||
                        rec.payloadOffset > actualDataSize ||
                        static_cast<uint64_t>(rec.dstSize) > (actualDataSize - rec.payloadOffset)) {
                        stopScan = true;
                        break;
                    }

                    BcPackCacheKey key{};
                    key.archiveBasenameHash = rec.archiveBasenameHash;
                    key.fileOffset          = rec.fileOffset;
                    key.fileSize            = rec.fileSize;
                    key.fileMtime           = rec.fileMtime;
                    key.srcSize             = rec.srcSize;
                    key.dstSize             = rec.dstSize;
                    key.intermediateSize    = rec.intermediateSize;
                    key.decoderVersion      = rec.decoderVersion;
                    key.bcpackMode          = rec.bcpackMode;
                    key.flags               = rec.flags;

                    const KeyFingerprint128 fp = ComputeKeyFingerprint(key);
                    if (fp.lo != rec.keyHashLo || fp.hi != rec.keyHashHi) {
                        stopScan = true;
                        break;
                    }

                    CacheEntry ce{};
                    ce.payloadOffset = rec.payloadOffset;
                    ce.payloadSize   = rec.dstSize;
                    ce.payloadCrc32c = rec.payloadCrc32c;
                    ce.decodeUs      = rec.decodeUs;
                    try {
                        loadedShards[static_cast<size_t>(fp.lo) & kIndexShardMask][key] = ce;
                    } catch (...) {
                        stopScan = true;
                        break;
                    }

                    const uint64_t entryEnd = rec.payloadOffset + static_cast<uint64_t>(rec.dstSize);
                    if (entryEnd > maxDataEnd) {
                        maxDataEnd = entryEnd;
                    }
                    validIndexBytes += sizeof(DiskIndexRecord);
                }
                if (bytesRead < toRead) {
                    break;
                }
            }
        }

        if (actualIndexSize != validIndexBytes) {
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(validIndexBytes);
            if (SetFilePointerEx(hIndex, pos, nullptr, FILE_BEGIN)) {
                SetEndOfFile(hIndex);
            }
        } else {
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(validIndexBytes);
            SetFilePointerEx(hIndex, pos, nullptr, FILE_BEGIN);
        }

        if (actualDataSize != maxDataEnd) {
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(maxDataEnd);
            if (SetFilePointerEx(hDataWrite, pos, nullptr, FILE_BEGIN)) {
                SetEndOfFile(hDataWrite);
            }
        }

        m_cacheDir         = std::move(cacheDir);
        m_maxCacheBytes    = maxBytes;
        m_dataWriteHandle  = hDataWrite;
        m_dataReadHandle   = hDataRead;
        m_indexHandle      = hIndex;
        m_dataWriteOffset  = maxDataEnd;
        m_currentDataBytes.store(maxDataEnd, std::memory_order_relaxed);
        m_capReached.store(maxDataEnd >= maxBytes, std::memory_order_relaxed);

        size_t entryCount = 0u;
        for (size_t s = 0u; s < kIndexShardCount; ++s) {
            AcquireSRWLockExclusive(&m_shards[s].lock);
            m_shards[s].map = std::move(loadedShards[s]);
            entryCount += m_shards[s].map.size();
            ReleaseSRWLockExclusive(&m_shards[s].lock);
        }
        m_entryCount.store(static_cast<uint64_t>(entryCount), std::memory_order_release);

        {
            std::lock_guard<std::mutex> wlock(m_writeMutex);
            m_stopping = false;
            m_pendingItems.clear();
            m_inFlightKeys.clear();
            m_pendingBytes = 0u;
            m_pendingItemCount.store(0u, std::memory_order_relaxed);
            m_pendingByteCount.store(0u, std::memory_order_relaxed);
        }

        try {
            m_writerThread = std::thread(&BcPackDiskCacheImpl::WriterMain, this);
        } catch (...) {
            CloseHandle(m_indexHandle);
            CloseHandle(m_dataReadHandle);
            CloseHandle(m_dataWriteHandle);
            m_indexHandle     = INVALID_HANDLE_VALUE;
            m_dataReadHandle  = INVALID_HANDLE_VALUE;
            m_dataWriteHandle = INVALID_HANDLE_VALUE;
            return;
        }

        m_enabled.store(true, std::memory_order_release);
        pc_compat::Trace(
            "[pc_compat][xcrdapi][bcpack_cache] enabled dir=%ls entries=%zu data_mib=%.2f cap_mib=%.1f",
            m_cacheDir.c_str(),
            entryCount,
            static_cast<double>(maxDataEnd) / (1024.0 * 1024.0),
            static_cast<double>(maxBytes) / (1024.0 * 1024.0));
    }

    void CloseLocked() noexcept {
        m_enabled.store(false, std::memory_order_release);

        {
            std::lock_guard<std::mutex> wlock(m_writeMutex);
            m_stopping = true;
        }
        m_writeCv.notify_all();

        if (m_writerThread.joinable()) {
            m_writerThread.join();
        }

        MaybeLogTelemetry(true);

        if (m_indexHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_indexHandle);
            m_indexHandle = INVALID_HANDLE_VALUE;
        }
        if (m_dataReadHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_dataReadHandle);
            m_dataReadHandle = INVALID_HANDLE_VALUE;
        }
        if (m_dataWriteHandle != INVALID_HANDLE_VALUE) {
            CloseHandle(m_dataWriteHandle);
            m_dataWriteHandle = INVALID_HANDLE_VALUE;
        }

        for (IndexShard& shard : m_shards) {
            AcquireSRWLockExclusive(&shard.lock);
            shard.map.clear();
            ReleaseSRWLockExclusive(&shard.lock);
        }
        m_entryCount.store(0ULL, std::memory_order_release);

        {
            std::lock_guard<std::mutex> wlock(m_writeMutex);
            m_pendingItems.clear();
            m_inFlightKeys.clear();
            m_pendingBytes = 0u;
            m_pendingItemCount.store(0u, std::memory_order_relaxed);
            m_pendingByteCount.store(0u, std::memory_order_relaxed);
        }
    }

    void WriterMain() noexcept {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            PendingWriteItem item{};
            {
                std::unique_lock<std::mutex> lock(m_writeMutex);
                m_writeCv.wait(lock, [this]() {
                    return m_stopping || !m_pendingItems.empty();
                });
                if (m_pendingItems.empty()) {
                    if (m_stopping) {
                        break;
                    }
                    continue;
                }
                item = std::move(m_pendingItems.front());
                m_pendingItems.pop_front();
                m_pendingBytes -= static_cast<size_t>(item.size);
                m_pendingItemCount.store(m_pendingItems.size(), std::memory_order_relaxed);
                m_pendingByteCount.store(m_pendingBytes, std::memory_order_relaxed);
            }

            PersistItem(item);

            {
                std::lock_guard<std::mutex> lock(m_writeMutex);
                m_inFlightKeys.erase(item.key);
            }
        }
    }

    void PersistItem(const PendingWriteItem& item) noexcept {
        if (!item.data || item.size == 0u ||
            m_dataWriteHandle == INVALID_HANDLE_VALUE ||
            m_indexHandle == INVALID_HANDLE_VALUE) {
            return;
        }

        const KeyFingerprint128 fp = item.fp;
        IndexShard& shard = m_shards[static_cast<size_t>(fp.lo) & kIndexShardMask];
        bool duplicate = false;
        AcquireSRWLockShared(&shard.lock);
        duplicate = (shard.map.find(item.key) != shard.map.end());
        ReleaseSRWLockShared(&shard.lock);
        if (duplicate) {
            return;
        }

        const uint64_t entryDiskBytes = sizeof(DiskDataHeader) + static_cast<uint64_t>(item.size);
        if (m_dataWriteOffset > m_maxCacheBytes || entryDiskBytes > (m_maxCacheBytes - m_dataWriteOffset)) {
            m_capReached.store(true, std::memory_order_relaxed);
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        const uint32_t payloadCrc = ComputeCrc32c(item.data.get(), static_cast<size_t>(item.size));

        DiskDataHeader dh{};
        dh.magic         = kDataHeaderMagic;
        dh.version       = kIndexFormatVersion;
        dh.payloadSize   = item.size;
        dh.payloadCrc32c = payloadCrc;
        dh.keyHashLo     = fp.lo;
        dh.keyHashHi     = fp.hi;

        LARGE_INTEGER seekPos{};
        seekPos.QuadPart = static_cast<LONGLONG>(m_dataWriteOffset);
        if (!SetFilePointerEx(m_dataWriteHandle, seekPos, nullptr, FILE_BEGIN) ||
            !WriteAllToHandle(m_dataWriteHandle, &dh, sizeof(dh)) ||
            !WriteAllToHandle(m_dataWriteHandle, item.data.get(), static_cast<size_t>(item.size))) {
            m_capReached.store(true, std::memory_order_relaxed);
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        const uint64_t payloadOffset = m_dataWriteOffset + sizeof(DiskDataHeader);

        DiskIndexRecord ir{};
        ir.magic               = kIndexRecordMagic;
        ir.formatVersion       = kIndexFormatVersion;
        ir.decoderVersion      = item.key.decoderVersion;
        ir.keyHashLo           = fp.lo;
        ir.keyHashHi           = fp.hi;
        ir.archiveBasenameHash = item.key.archiveBasenameHash;
        ir.fileOffset          = item.key.fileOffset;
        ir.fileSize            = item.key.fileSize;
        ir.fileMtime           = item.key.fileMtime;
        ir.payloadOffset       = payloadOffset;
        ir.srcSize             = item.key.srcSize;
        ir.dstSize             = item.key.dstSize;
        ir.intermediateSize    = item.key.intermediateSize;
        ir.payloadCrc32c       = payloadCrc;
        ir.decodeUs            = item.decodeUs;
        ir.bcpackMode          = item.key.bcpackMode;
        ir.flags               = item.key.flags;
        ir.reserved            = 0u;
        ir.reserved2           = 0u;
        ir.recordCrc32c        = ComputeCrc32c(
            reinterpret_cast<const uint8_t*>(&ir),
            sizeof(DiskIndexRecord) - sizeof(ir.recordCrc32c));

        if (!WriteAllToHandle(m_indexHandle, &ir, sizeof(ir))) {
            m_capReached.store(true, std::memory_order_relaxed);
            m_writeDrops.fetch_add(1u, std::memory_order_relaxed);
            return;
        }

        m_dataWriteOffset += entryDiskBytes;
        m_currentDataBytes.store(m_dataWriteOffset, std::memory_order_relaxed);

        CacheEntry ce{};
        ce.payloadOffset = payloadOffset;
        ce.payloadSize   = item.size;
        ce.payloadCrc32c = payloadCrc;
        ce.decodeUs      = item.decodeUs;

        bool inserted = false;
        AcquireSRWLockExclusive(&shard.lock);
        try {
            auto res = shard.map.insert_or_assign(item.key, ce);
            inserted = res.second;
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&shard.lock);
        if (inserted) {
            m_entryCount.fetch_add(1ULL, std::memory_order_release);
        }

        m_writes.fetch_add(1u, std::memory_order_relaxed);
    }

    std::mutex m_lifecycleMutex;
    UINT32 m_poolRefs = 0u;

    std::atomic<bool> m_enabled{false};
    std::atomic<bool> m_capReached{false};
    std::wstring m_cacheDir;
    uint64_t m_maxCacheBytes = BcPackDiskCache::kDefaultMaxCacheBytes;

    HANDLE m_dataWriteHandle = INVALID_HANDLE_VALUE;
    HANDLE m_dataReadHandle  = INVALID_HANDLE_VALUE;
    HANDLE m_indexHandle     = INVALID_HANDLE_VALUE;
    uint64_t m_dataWriteOffset = 0ULL;

    std::array<IndexShard, kIndexShardCount> m_shards{};
    std::atomic<uint64_t> m_entryCount{0ULL};

    std::mutex m_writeMutex;
    std::condition_variable m_writeCv;
    std::deque<PendingWriteItem> m_pendingItems;
    std::unordered_set<BcPackCacheKey, BcPackCacheKeyHash> m_inFlightKeys;
    size_t m_pendingBytes = 0u;
    std::atomic<size_t> m_pendingItemCount{0u};
    std::atomic<size_t> m_pendingByteCount{0u};
    bool m_stopping = false;
    std::thread m_writerThread;

    std::atomic<uint64_t> m_hits{0ULL};
    std::atomic<uint64_t> m_misses{0ULL};
    std::atomic<uint64_t> m_hitBytes{0ULL};
    std::atomic<uint64_t> m_savedUs{0ULL};
    std::atomic<uint64_t> m_writes{0ULL};
    std::atomic<uint64_t> m_writeDrops{0ULL};
    std::atomic<uint64_t> m_currentDataBytes{0ULL};
    std::atomic<uint64_t> m_telemetryCounter{0ULL};
};

BcPackDiskCacheImpl& GetImpl() noexcept {
    static BcPackDiskCacheImpl s_impl;
    return s_impl;
}

} // namespace

uint64_t HashArchiveBasenameLower(const wchar_t* basename) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    if (!basename) {
        return h;
    }
    for (const wchar_t* p = basename; *p != L'\0'; ++p) {
        const wchar_t c = static_cast<wchar_t>(std::towlower(*p));
        h ^= static_cast<uint64_t>(c);
        h *= 0x100000001B3ULL;
    }
    return h;
}

BcPackDiskCache& BcPackDiskCache::Get() noexcept {
    static BcPackDiskCache s_cache;
    return s_cache;
}

void BcPackDiskCache::OnPoolAcquire() noexcept {
    GetImpl().OnPoolAcquire();
}

void BcPackDiskCache::OnPoolRelease() noexcept {
    GetImpl().OnPoolRelease();
}

bool BcPackDiskCache::IsEnabled() const noexcept {
    return GetImpl().IsEnabled();
}

bool BcPackDiskCache::TryReadHit(
    const BcPackCacheKey& key,
    uint8_t* dst,
    UINT32 dstSize,
    HANDLE overlapEvent,
    bool* outAccessError) noexcept {
    return GetImpl().TryReadHit(key, dst, dstSize, overlapEvent, outAccessError);
}

void BcPackDiskCache::EnqueueWrite(
    const BcPackCacheKey& key,
    const uint8_t* src,
    UINT32 srcSize,
    uint64_t decodeElapsedUs) noexcept {
    GetImpl().EnqueueWrite(key, src, srcSize, decodeElapsedUs);
}

BcPackCacheStatsSnapshot BcPackDiskCache::GetStatsSnapshot() const noexcept {
    return GetImpl().GetStatsSnapshot();
}

} // namespace xcrdapi_internal
