#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace xcrdapi_internal {

struct BcPackCacheKey {
    uint64_t archiveBasenameHash = 0ULL;
    uint64_t fileOffset          = 0ULL;
    uint64_t fileSize            = 0ULL;
    uint64_t fileMtime           = 0ULL;
    uint32_t srcSize             = 0u;
    uint32_t dstSize             = 0u;
    uint32_t intermediateSize    = 0u;
    uint16_t decoderVersion      = 0u;
    uint8_t  bcpackMode          = 0u;
    uint8_t  flags               = 0u; // bit 0: useZlib

    bool operator==(const BcPackCacheKey& o) const noexcept {
        return archiveBasenameHash == o.archiveBasenameHash &&
               fileOffset          == o.fileOffset &&
               fileSize            == o.fileSize &&
               fileMtime           == o.fileMtime &&
               srcSize             == o.srcSize &&
               dstSize             == o.dstSize &&
               intermediateSize    == o.intermediateSize &&
               decoderVersion      == o.decoderVersion &&
               bcpackMode          == o.bcpackMode &&
               flags               == o.flags;
    }
};

struct BcPackCacheStatsSnapshot {
    uint64_t hits       = 0ULL;
    uint64_t misses     = 0ULL;
    uint64_t hitBytes   = 0ULL;
    uint64_t savedUs    = 0ULL;
    uint64_t writes     = 0ULL;
    uint64_t writeDrops = 0ULL;
    uint64_t dataBytes  = 0ULL;
    uint64_t entryCount = 0ULL;
};

// 64-bit case-insensitive FNV-1a hash of archive basename (e.g. "textures_0.bin").
uint64_t HashArchiveBasenameLower(const wchar_t* basename) noexcept;

class BcPackDiskCache {
public:
    static constexpr uint16_t kDecoderVersion       = 1u;
    static constexpr uint64_t kDefaultMaxCacheBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL; // 4 GiB

    static BcPackDiskCache& Get() noexcept;

    // Lifecycle tied to SharedWorkerPool acquire/release so the background writer
    // always drains and joins cleanly outside DllMain / Windows loader lock.
    void OnPoolAcquire() noexcept;
    void OnPoolRelease() noexcept;

    bool IsEnabled() const noexcept;

    // Thread-safe concurrent lock-free overlapped ReadFile from data.bin directly into dst.
    // Returns true ONLY on exact key match + complete read + CRC32C match.
    // Fail-open on any miss/I/O/CRC error. Sets *outAccessError = true if ReadFile or CRC
    // hit a caller buffer access error.
    bool TryReadHit(
        const BcPackCacheKey& key,
        uint8_t* dst,
        UINT32 dstSize,
        HANDLE overlapEvent,
        bool* outAccessError = nullptr) noexcept;

    // Non-blocking async enqueue of decoded raw RDNA2 BC blocks for background persistence.
    // Copies src[0..srcSize) safely (SEH-guarded) into a bounded queue; silently drops
    // when disabled, cap reached, or write queue full.
    void EnqueueWrite(
        const BcPackCacheKey& key,
        const uint8_t* src,
        UINT32 srcSize,
        uint64_t decodeElapsedUs) noexcept;

    BcPackCacheStatsSnapshot GetStatsSnapshot() const noexcept;

private:
    BcPackDiskCache() = default;
    ~BcPackDiskCache() = default;

    BcPackDiskCache(const BcPackDiskCache&) = delete;
    BcPackDiskCache& operator=(const BcPackDiskCache&) = delete;
};

} // namespace xcrdapi_internal
