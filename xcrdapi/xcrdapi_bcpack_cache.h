#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>

namespace xcrdapi_internal {

struct BcPackCacheKey {
    uint64_t archiveFileId       = 0ULL;
    uint32_t archiveVolumeSerial = 0u;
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
        return archiveFileId       == o.archiveFileId &&
               archiveVolumeSerial == o.archiveVolumeSerial &&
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

class BcPackDiskCache {
public:
    static constexpr uint16_t kDecoderVersion       = 3u;
    static constexpr size_t kDataHeaderBytes = 32u;
    static constexpr uint64_t kDefaultMaxCacheBytes = 4ULL * 1024ULL * 1024ULL * 1024ULL; // 4 GiB

    static BcPackDiskCache& Get() noexcept;

    // Lifecycle tied to StorageQueue session acquire/release so the background writer
    // always drains and joins cleanly outside DllMain / Windows loader lock.
    void OnPoolAcquire() noexcept;
    void OnPoolRelease() noexcept;

    bool CanUseCodec(uint8_t mode, bool allowWrite) const noexcept;

    // Allocate worker-local write-back scratch only after an exact key match.
    // Returns its payload bytes only after validating the record identity and CRC.
    using AcquireScratchFn = uint8_t* (*)(void*, UINT32) noexcept;
    uint8_t* TryReadHit(
        const BcPackCacheKey& key,
        HANDLE overlapEvent,
        AcquireScratchFn acquireScratch,
        void* scratchContext) noexcept;

    // Non-blocking async enqueue of decoded raw RDNA2 BC blocks for background persistence.
    // Copies src[0..srcSize) safely (SEH-guarded) into a bounded queue; silently drops
    // when disabled, cap reached, or write queue full.
    void EnqueueWrite(
        const BcPackCacheKey& key,
        const uint8_t* src,
        UINT32 srcSize,
        uint64_t decodeElapsedUs) noexcept;

private:
    BcPackDiskCache() = default;
    ~BcPackDiskCache() = default;

    BcPackDiskCache(const BcPackDiskCache&) = delete;
    BcPackDiskCache& operator=(const BcPackDiskCache&) = delete;
};

} // namespace xcrdapi_internal
