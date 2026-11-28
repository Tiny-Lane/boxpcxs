#pragma once

#include "../d3d12_xs_uma_internal.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../memory/scarlett_write_watch_journal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::cmdlist3d {

bool ValidateUmaMipDataReady(
    const void* src,
    SIZE_T bytes,
    bool isLargeMip0,
    bool allowZeroTail,
    bool& outReady,
    bool pagesAlreadyValidated = false) noexcept;

bool FormatUmaMemoryDomainTelemetry(char* outBuf, size_t outBufBytes) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d

namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal {

using cmdlist3d::FormatUmaMemoryDomainTelemetry;

class UmaTextureAheadUploader;

inline bool IsDllShutdownInProgress() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
    static const RtlDllShutdownInProgressFn s_fn = []() noexcept -> RtlDllShutdownInProgressFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll
            ? reinterpret_cast<RtlDllShutdownInProgressFn>(
                  GetProcAddress(ntdll, "RtlDllShutdownInProgress"))
            : nullptr;
    }();
    return s_fn && (s_fn() != 0);
}

inline constexpr UINT64 kUploadBudgetFrameShift = 32u;
inline constexpr UINT64 kUploadBudgetBytesMask = 0xFFFFFFFFull;
inline constexpr UINT64 kUploadBudgetFrameTagMask = 0x7FFFFFFFull;
inline constexpr UINT64 kUploadBudgetInvalidFrameTag = 0xFFFFFFFFull;
inline constexpr UINT64 kUploadBudgetInitialPacked =
    kUploadBudgetInvalidFrameTag << kUploadBudgetFrameShift;

inline constexpr UINT64 kTailBudgetBytesMask = 0x00FFFFFFull;
inline constexpr UINT64 kTailBudgetCountShift = 24u;
inline constexpr UINT64 kTailBudgetCountMask = 0xFFFull;
inline constexpr UINT64 kTailBudgetFrameShift = 36u;
inline constexpr UINT64 kTailBudgetFrameTagMask = 0x07FFFFFFull;
inline constexpr UINT64 kTailBudgetInvalidFrameTag = 0x0FFFFFFFull;
inline constexpr UINT64 kTailBudgetInitialPacked =
    kTailBudgetInvalidFrameTag << kTailBudgetFrameShift;

inline constexpr UINT64 kUploadTimeBudgetFrameShift = 32u;
inline constexpr UINT64 kUploadTimeBudgetUsMask = 0xFFFFFFFFull;
inline constexpr UINT64 kUploadTimeBudgetFrameTagMask = 0x7FFFFFFFull;
inline constexpr UINT64 kUploadTimeBudgetInvalidFrameTag = 0xFFFFFFFFull;
inline constexpr UINT64 kUploadTimeBudgetInitialPacked =
    kUploadTimeBudgetInvalidFrameTag << kUploadTimeBudgetFrameShift;

inline constexpr UINT kUmaUpgradeProbesPerFrame = 384u;
inline constexpr UINT kUmaUpgradeRotatingProbesPerFrame = 320u;
inline constexpr UINT kUmaUpgradeGeneralProbesPerFrame =
    kUmaUpgradeProbesPerFrame - kUmaUpgradeRotatingProbesPerFrame;
inline constexpr UINT kUmaUpgradePriorityProbesPerFrame = 1024u;
inline constexpr UINT kUmaUpgradePhaseBuckets = 7u;
inline constexpr UINT kUmaZeroRetryProbesPerFrame = 256u;
inline constexpr UINT64 kUmaUpgradeRetryMaxFrames = 4u;
inline constexpr UINT64 kUmaZeroRetryMaxFrames = 4u;
inline constexpr UINT kDefaultMax3dTexUploadsPerFrame = 512u;
inline constexpr UINT kWarmupMax3dTexUploadsPerFrame = 1024u;
inline constexpr UINT64 kDefaultMax3dTexUploadBytesPerFrameGpu = 128ull * 1024ull * 1024ull;
inline constexpr UINT64 kDefaultMax3dTexUploadBytesPerFrameCpu = 24ull * 1024ull * 1024ull;
inline constexpr UINT64 kWarmupMax3dTexUploadBytesPerFrameGpu = 192ull * 1024ull * 1024ull;
inline constexpr UINT64 kWarmupMax3dTexUploadBytesPerFrameCpu = 32ull * 1024ull * 1024ull;
inline constexpr UINT kBatchMax3dTexUploadsPerFrame = 1024u;
inline constexpr UINT kBatchWarmupMax3dTexUploadsPerFrame = 2048u;
inline constexpr UINT64 kBatchMax3dTexUploadBytesPerFrameGpu = 384ull * 1024ull * 1024ull;
inline constexpr UINT64 kBatchWarmupMax3dTexUploadBytesPerFrameGpu = 512ull * 1024ull * 1024ull;
inline constexpr UINT64 kDefaultBatchUmaFrameBudgetUs = 30000ull;
inline constexpr UINT64 kWarmupBatchUmaFrameBudgetUs = 64000ull;
inline constexpr UINT64 kBatchUmaTailGraceUs = 8000ull;
inline constexpr UINT kWarmup3dFrameCount = 30u;
inline constexpr UINT kReservedTailMipMaxUploadsPerFrame = 1024u;
inline constexpr UINT64 kReservedTailMipMaxBytesPerFrame = 12ull * 1024ull * 1024ull;
inline constexpr UINT kReservedTailMipCutoutMaxUploadsPerFrame = 1536u;
inline constexpr UINT64 kReservedTailMipCutoutMaxBytesPerFrame = 15ull * 1024ull * 1024ull;
inline constexpr UINT64 kReservedTailMipMaxSingleBytes = 64ull * 1024ull;
inline constexpr UINT kMaxCutoutProbesPerFrame = 64u;
inline constexpr UINT kWarmupMaxCutoutProbesPerFrame = 128u;

static_assert(kReservedTailMipCutoutMaxUploadsPerFrame <= kTailBudgetCountMask);
static_assert(kReservedTailMipCutoutMaxBytesPerFrame <= kTailBudgetBytesMask);

struct UmaDetileTelemetry {
    std::atomic<UINT64> gpuHits{0ull};
    std::atomic<UINT64> cpuFallbackSmall{0ull};
    std::atomic<UINT64> cpuFallbackFmt{0ull};
    std::atomic<UINT64> cpuFallbackOther{0ull};
    std::atomic<UINT64> fastCacheHits{0ull};
    std::atomic<UINT64> matCacheHits{0ull};
    std::atomic<UINT64> totalUploadTicks{0ull};
};

struct UmaMaterialTelemetry {
    std::atomic<UINT64> lazyMaterialized{0ull};
    std::atomic<UINT64> deferredUmaMaterialized{0ull};
    std::atomic<UINT64> umaNotReadyZeroBc7{0ull};
    std::atomic<UINT64> umaNotReadyZeroOther{0ull};
    std::atomic<UINT64> umaNotReadyBudgetHit{0ull};
    std::atomic<UINT64> mipUpgradesOk{0ull};
    std::atomic<UINT64> tailMipFallbackOk{0ull};
    std::atomic<UINT64> asyncDetileSubmitted{0ull};
    std::atomic<UINT64> asyncDetileCompleted{0ull};
    std::atomic<UINT64> asyncCopySubmitted{0ull};
    std::atomic<UINT64> asyncCopyCompleted{0ull};
    std::atomic<UINT64> smoothColdTrims{0ull};
    std::atomic<UINT64> smoothColdTrimEvictedBytes{0ull};
    std::atomic<UINT64> smoothStagingTrimBytes{0ull};
    std::atomic<UINT64> smoothRetiredDrainedBytes{0ull};
    std::atomic<UINT64> writeWatchSkipped{0ull};
    std::atomic<UINT64> writeWatchDirty{0ull};
};

UmaDetileTelemetry& GlobalUmaDetileTelemetry() noexcept;
UmaMaterialTelemetry& GlobalUmaMaterialTelemetry() noexcept;

inline bool IsBc7Format(DXGI_FORMAT fmt) noexcept
{
    return fmt == DXGI_FORMAT_BC7_TYPELESS ||
           fmt == DXGI_FORMAT_BC7_UNORM ||
           fmt == DXGI_FORMAT_BC7_UNORM_SRGB;
}

inline bool CanFormatHaveCutoutAlpha(
    DXGI_FORMAT fmtA,
    DXGI_FORMAT fmtB = DXGI_FORMAT_UNKNOWN) noexcept
{
    (void)fmtA;
    (void)fmtB;
    return false;
}

double QpcTicksToMs(UINT64 ticks) noexcept;
UINT64 QpcTicksToUs(UINT64 ticks) noexcept;

inline void NoteFastCacheHit(UmaDetileTelemetry& stats) noexcept
{
    static thread_local UINT64 tlHits = 0ull;
    if (++tlHits >= 64ull) {
        stats.fastCacheHits.fetch_add(tlHits, std::memory_order_relaxed);
        tlHits = 0ull;
    }
}

inline void NoteMatCacheHit(UmaDetileTelemetry& stats) noexcept
{
    static thread_local UINT64 tlHits = 0ull;
    if (++tlHits >= 64ull) {
        stats.matCacheHits.fetch_add(tlHits, std::memory_order_relaxed);
        tlHits = 0ull;
    }
}

inline void AtomicMaxU64Release(std::atomic<UINT64>& target, UINT64 value) noexcept
{
    UINT64 cur = target.load(std::memory_order_relaxed);
    while (cur < value) {
        if (target.compare_exchange_weak(
                cur, value, std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
    }
}

inline void DecrementAtomicU64Saturating(std::atomic<UINT64>& counter) noexcept
{
    UINT64 cur = counter.load(std::memory_order_relaxed);
    while (cur > 0ull) {
        if (counter.compare_exchange_weak(
                cur, cur - 1ull, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

inline void DecrementAtomicU32Saturating(std::atomic<UINT>& counter) noexcept
{
    UINT cur = counter.load(std::memory_order_relaxed);
    while (cur > 0u) {
        if (counter.compare_exchange_weak(
                cur, cur - 1u, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return;
        }
    }
}

enum class UpgradeProbeLane : uint8_t {
    None = 0u,
    Priority = 1u,
    Rotating = 2u,
    General = 3u,
};

struct PublishedMipSpan {
    UINT mip = 0u;
    UINT count = 0u;
};

struct L2PublishResult {
    PublishedMipSpan span{};
    bool shouldMirrorShared = false;
    bool recordedTailFallbackOnly = false;
};

struct SharedMirrorItem {
    ID3D12Resource* tex = nullptr;
    UINT64 umaBaseAddress = 0ull;
    UINT64 umaBackingBytes = 0ull;
    UINT usableMipCount = 0u;
    PublishedMipSpan published{};
    PublishedMipSpan finalSpan{};
    bool recordedTailFallbackOnly = false;
};

struct ZeroRetryMirrorItem {
    ID3D12Resource* tex = nullptr;
    UINT64 nextZeroRetryFrame = 0ull;
};

struct UmaUpgradeState {
    UINT64 instanceId = []() noexcept -> UINT64 {
        static std::atomic<UINT64> s_nextId{1ull};
        return s_nextId.fetch_add(1ull, std::memory_order_relaxed);
    }();

    struct UploadedL2Entry {
        UINT64 evictionEpoch = 0ull;
        bool hasUploaded = false;
        UINT mip = 0u;
        UINT count = 0u;
        UINT usableMipCount = 0u;
        bool hasUpgradeRetry = false;
        UINT64 upgradeRetryFrame = 0ull;
        UINT64 upgradeXmemGen = 0ull;
        UINT upgradeMinAllowedMip = 0u;
        UINT8 upgradeShift = 0u;
        bool upgradeBudgetDeferred = false;
        bool hasZeroRetry = false;
        UINT64 zeroRetryFrame = 0ull;
        UINT64 zeroRetryEpoch = 0ull;
        UINT64 zeroRetryXmemGen = 0ull;
        UINT64 lastZeroMissFrame = UINT64_MAX;
        UINT8 zeroTailMissCount = 0u;
        UINT8 zeroRetryShift = 0u;
        UINT8 targetedGraceProbes = 0u;
        bool isNonUma = false;
        UINT64 nonUmaFrameIndex = UINT64_MAX;
        bool tailFallbackPendingSameFrame = false;
        UINT64 tailFallbackFrameIndex = UINT64_MAX;
        const ScarlettCommandList* tailFallbackList = nullptr;
        UINT64 tailFallbackGeneration = 0ull;
        bool cutoutProbeDeferred = false;
        UINT64 budgetDeferFrameIndex = UINT64_MAX;
        UINT8 budgetDeferCount = 0u;
        UINT64 lastUsedFrame = 0ull;
        bool asyncInFlight = false;
        bool inlineUploadStarted = false;
        UINT64 asyncFenceValue = 0ull;
        bool writeWatchTracked = false;
        UINT64 writeWatchCpuBase = 0ull;
        UINT64 writeWatchBytes = 0ull;
        UINT64 writeWatchXmemGen = 0ull;
        UINT64 writeWatchEpoch = 0ull;
    };

    static bool IsMissingLowerMips(UINT mip, UINT count, UINT usableMipCount) noexcept
    {
        return (usableMipCount > 0u) && (count > 0u) && (mip + count < usableMipCount);
    }

    static bool IsTailFallbackPendingForOtherList(
        const UploadedL2Entry& entry,
        const ScarlettCommandList* self,
        UINT64 curFrameIndex) noexcept
    {
        return entry.tailFallbackPendingSameFrame &&
               (entry.tailFallbackFrameIndex == curFrameIndex) &&
               (!self || entry.tailFallbackList != self ||
                entry.tailFallbackGeneration != self->recordingGeneration);
    }

    struct UploadedL2Shard {
        mutable std::shared_mutex mutex;
        std::unordered_map<ID3D12Resource*, UploadedL2Entry> map;
        uint64_t cacheLinePad[8]{};
    };

    static constexpr size_t kUploadedL2Shards = 64u;
    static constexpr size_t kUploadedL2MaxPerShard = 1024u;

    UmaUpgradeState() noexcept = default;
    ~UmaUpgradeState() noexcept;
    UmaUpgradeState(const UmaUpgradeState&) = delete;
    UmaUpgradeState& operator=(const UmaUpgradeState&) = delete;

    std::array<UploadedL2Shard, kUploadedL2Shards> uploadedL2;
    std::atomic<UINT64> upgradeProbeBudget{0ull};
    std::atomic<UINT64> upgradeRotatingProbeBudget{0ull};
    std::atomic<UINT64> upgradePriorityProbeBudget{0ull};
    std::atomic<UINT64> zeroProbeBudget{0ull};
    std::atomic<UINT64> cutoutProbeBudget{0ull};
    std::atomic<UINT64> packedUploadByteBudget{kUploadBudgetInitialPacked};
    std::atomic<UINT64> packedTailMipBudget{kTailBudgetInitialPacked};
    std::atomic<UINT64> packedUploadTimeBudget{kUploadTimeBudgetInitialPacked};
    std::atomic<UINT64> uploadTimeChargeFrame{UINT64_MAX};
    std::atomic<UINT64> uploadTimeChargeEndQpc{0ull};
    std::atomic<UINT64> first3dFrameIndex{UINT64_MAX};

    std::mutex gpuDetilerMutex;
    std::shared_ptr<pc_compat::Rdna2DetileCs> gpuDetiler;
    std::atomic<pc_compat::Rdna2DetileCs*> gpuDetilerFast{nullptr};
    std::atomic<bool> gpuDetilerAttempted{false};

    std::mutex asyncUploaderMutex;
    std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader> asyncUploader;
    std::atomic<pc_compat::Rdna2AsyncTextureUploader*> asyncUploaderFast{nullptr};
    std::atomic<bool> asyncUploaderAttempted{false};
    std::atomic<UINT64> asyncComputeInFlight{0ull};
    std::atomic<bool> asyncComputePollBusy{false};

    std::mutex aheadUploaderMutex;
    std::shared_ptr<UmaTextureAheadUploader> aheadUploader;
    std::atomic<UmaTextureAheadUploader*> aheadUploaderFast{nullptr};
    std::atomic<bool> aheadUploaderAttempted{false};
    std::atomic<UINT64> asyncCopyInFlight{0ull};
    std::atomic<bool> asyncCopyPollBusy{false};

    std::atomic<UINT64> lastSmoothVramMaintFrame{UINT64_MAX};
    std::atomic<UINT64> lastSmoothEvictFrame{0ull};
    std::atomic<bool> hasPendingRetiredDrain{false};
    std::mutex smoothStagingMutex;
    UINT64 lastDetilerRecycleFrame = 0ull;
    UINT64 lastAsyncRecycleFrame = 0ull;
    std::vector<std::pair<UINT64, std::shared_ptr<pc_compat::Rdna2DetileCs>>> retiredDetilers;
    std::vector<std::pair<UINT64, std::shared_ptr<pc_compat::Rdna2AsyncTextureUploader>>> retiredAsyncUploaders;

    std::mutex memoryDomainsMutex;
    std::unique_ptr<pc_compat::ScarlettMemoryDomains> memoryDomains;
    std::atomic<pc_compat::ScarlettMemoryDomains*> memoryDomainsFast{nullptr};
    std::atomic<bool> memoryDomainsAttempted{false};
    std::atomic<UINT64> lastMemoryDomainsRefreshFrame{UINT64_MAX};
    std::optional<pc_compat::ScarlettMemoryDomains::Reservation> gpuPrivateReservation;
    std::optional<pc_compat::ScarlettMemoryDomains::Reservation> cpuPrivateReservation;
    std::optional<pc_compat::ScarlettMemoryDomains::Reservation> sharedUmaReservation;
    std::atomic<UINT64> trackedGpuPrivateBytes{0ull};
    std::atomic<UINT64> trackedCpuPrivateBytes{0ull};
    std::atomic<UINT64> trackedSharedUmaBytes{0ull};

    std::mutex writeWatchMutex;
    std::unique_ptr<pc_compat::ScarlettWriteWatchJournal> writeWatchJournal;
    std::atomic<pc_compat::ScarlettWriteWatchJournal*> writeWatchJournalFast{nullptr};
    std::atomic<bool> writeWatchAttempted{false};
};

inline size_t UploadedL2ShardIndex(ID3D12Resource* tex) noexcept
{
    return static_cast<size_t>(SplitMix64(reinterpret_cast<uintptr_t>(tex)) &
                               (UmaUpgradeState::kUploadedL2Shards - 1u));
}

struct BatchPendingDetileItem {
    size_t reqIndex = 0u;
    ID3D12Resource* tex = nullptr;
    UINT minAllowedMip = 0u;
    UINT mipStart = 0u;
    UINT mipCount = 0u;
    UINT usableMipCount = 0u;
    bool hasExisting = false;
    UINT existingMip = 0u;
    UINT existingCount = 0u;
    UINT8 upgradeFailShift = 0u;
    bool isTargetedDirty = false;
    bool allowZeroTail = false;
    bool probeAuthorized = false;
    bool isLowerMipFill = false;
    bool wasBudgetTrimmed = false;
    bool isTailFallback = false;
    UINT64 targetedInvalidatedGen = 0ull;
    UINT64 targetedPriorityGen = 0ull;
    UpgradeProbeLane probeLane = UpgradeProbeLane::None;
    UINT64 syntheticBase = 0ull;
    UINT64 listKeyHash = 0ull;
    UINT64 reservedBytes = 0ull;
    UINT64 firstMipBytes = 0ull;
    std::array<UINT64, std::tuple_size_v<decltype(pc_compat::ScarlettTextureLayout::mips)>> prefixBytes{};
    D3D12_RESOURCE_DESC texDesc{};
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry umaSource{};
    pc_compat::ScarlettTextureLayout texLayout{};
    pc_compat::Rdna2DetileCs::DetileRejectReason rejectReason =
        pc_compat::Rdna2DetileCs::DetileRejectReason::NotReady;
    bool probeCutout = false;
};

struct BatchFallbackItem {
    size_t reqIndex = 0u;
    bool probeAuthorized = false;
};

inline UINT64 ComputeUmaMipSliceReadBytes(
    const pc_compat::ScarlettTextureLayout& layout,
    UINT level) noexcept
{
    if (level >= layout.mipLevels) {
        return 0ull;
    }
    const auto& mip = layout.mips[level];
    if (!layout.pattern2d && !layout.pattern3d) {
        const UINT depth = layout.volume ? mip.realDepth : 1u;
        if (depth == 0u || mip.heightElements == 0u || mip.widthElements == 0u) {
            return 0ull;
        }
        const UINT64 srcRowBytes =
            static_cast<UINT64>(mip.widthElements) * static_cast<UINT64>(layout.format.bytes);
        return static_cast<UINT64>(depth - 1u) * static_cast<UINT64>(mip.slice2DSizeBytes) +
               static_cast<UINT64>(mip.heightElements - 1u) * static_cast<UINT64>(mip.rowPitchBytes) +
               srcRowBytes;
    }
    return static_cast<UINT64>(layout.volume ? mip.sizeBytes : mip.slice2DSizeBytes);
}

inline UINT64 ComputeUmaMipAllSlicesBytes(
    const pc_compat::ScarlettTextureLayout& layout,
    UINT level) noexcept
{
    const UINT64 sliceBytes = ComputeUmaMipSliceReadBytes(layout, level);
    const UINT slices = layout.volume ? 1u : layout.slices;
    if (sliceBytes == 0ull || slices == 0u) {
        return 0ull;
    }
    if (sliceBytes > pc_compat::kMaxSingleUploadBytes / static_cast<UINT64>(slices)) {
        return pc_compat::kMaxSingleUploadBytes + 1ull;
    }
    return sliceBytes * static_cast<UINT64>(slices);
}

inline bool IsFullContiguousMultiSliceRange(
    UINT mipStart,
    UINT mipCount,
    UINT desktopMips,
    UINT slices) noexcept
{
    return (slices > 1u) && (desktopMips > 0u) && (mipStart == 0u) && (mipCount == desktopMips);
}

inline bool TryResolveUmaSourceMeta(
    ScarlettCommandList* self,
    ID3D12Resource* tex,
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry& outSource) noexcept
{
    outSource.baseAddress = 0ull;
    outSource.backingBytes = 0ull;
    outSource.scarlettDesc = {};
    if (!self || !tex) {
        return false;
    }
    if (self->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
        if (self->resourceRegistry->TryPeekByNativeMetadata(tex, spanMeta)) {
            outSource.baseAddress = spanMeta.baseAddress;
            outSource.backingBytes = spanMeta.backingBytes;
            outSource.scarlettDesc = spanMeta.scarlettDesc;
            outSource.desc = spanMeta.desc;
            outSource.offset = spanMeta.offset;
            outSource.exactBase = spanMeta.exactBase;
            return true;
        }
    }
    if (self->srvBacking) {
        pc_compat::ScarlettSrvBackingResolver::UmaTextureMeta umaMeta{};
        if (self->srvBacking->ResolveUmaTextureByNative(tex, umaMeta)) {
            outSource.baseAddress = umaMeta.titleAddress;
            outSource.backingBytes = umaMeta.backingBytes;
            outSource.scarlettDesc = umaMeta.scarlettDesc;
            return true;
        }
    }
    return false;
}

bool RetainTransferResourceDedup(
    ScarlettCommandList* self,
    ID3D12Resource* res,
    size_t* outIndex = nullptr) noexcept;

void StoreLocalTailMip(
    const ScarlettCommandList* self,
    UINT64 curEvictionEpoch,
    UINT64 curTargetedGen,
    ID3D12Resource* tex,
    UINT mip,
    UINT count,
    bool hasCutoutAlpha,
    bool cutoutProbed) noexcept;

bool LookupLocalTailMip(
    const ScarlettCommandList* self,
    UINT64 curEvictionEpoch,
    UINT64 curTargetedGen,
    ID3D12Resource* tex,
    bool needCutout,
    UINT& outMip,
    UINT& outCount,
    bool& outHasCutout) noexcept;

UINT64 QueryXMemMappingGeneration() noexcept;
bool TryGetEnvMax3dTexUploadsOverride(UINT& outMax) noexcept;

} // namespace pc_compat::d3d12_internal::cmdlist3d::uma_internal
