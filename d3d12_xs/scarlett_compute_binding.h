#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "scarlett_compute_translation.h"
#include "translated/compute_dispatch_geometry.h"
#include "scarlett_descriptor_bridge.h"
#include "scarlett_fallback_sampler_heap.h"
#include "../common/recording_pointer_set.h"
#include "../common/runtime_context.h"
#include "../debug_trace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <functional>
#include <map>
#include <new>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace pc_compat::scarlett_compute {

inline constexpr UINT kScarlettDispatchFlagThreadDimensions = 0x20u;

bool ResolveComputeUavTokenResource(
    const ScarlettDescriptorBridge* descriptors,
    const ScarlettDescriptorBridge::CpuMirrorToken& token,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outResource,
    bool& outIsNull,
    D3D12_UNORDERED_ACCESS_VIEW_DESC* outView = nullptr,
    bool* mayHaveCounter = nullptr) noexcept;

bool RecordComputeShadowCopy(
    const ScarlettDescriptorBridge& descriptors,
    ID3D12GraphicsCommandList* desktop,
    const ScarlettDescriptorBridge::UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceState,
    bool preDispatch,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& keepAlive,
    bool* clobberedGraphics = nullptr,
    std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates = {},
    bool avoidDepthDraw = false,
    bool* pipelineStatisticsConflict = nullptr) noexcept;

bool DispatchThreadDimensionsEnabled() noexcept;

inline constexpr UINT DivideRoundUpU32(UINT numerator, UINT denominator) noexcept
{
    if (numerator == 0u || denominator <= 1u) {
        return numerator;
    }
    return ((numerator - 1u) / denominator) + 1u;
}

inline constexpr bool ResolveTranslatedGuestDispatchGroups(
    std::array<UINT, 3>& groups,
    const std::array<UINT, 3>& guestGroupDimensions,
    bool usesThreadDimensions) noexcept
{
    if (!usesThreadDimensions) return true;
    if (guestGroupDimensions[0] == 0u || guestGroupDimensions[1] == 0u ||
        guestGroupDimensions[2] == 0u) {
        return false;
    }
    for (size_t axis = 0u; axis < groups.size(); ++axis) {
        groups[axis] = DivideRoundUpU32(groups[axis], guestGroupDimensions[axis]);
    }
    return true;
}

std::array<UINT, 3> ParseComputeDxilPsv0ThreadGroupDimensions(
    std::span<const uint8_t> dxil) noexcept;

template <typename PlanT>
inline std::array<UINT, 3> ResolveTranslatedComputeThreadGroupDimensions(const PlanT& plan) noexcept
{
    if constexpr (requires { plan.threadGroupDimensions; }) {
        if (plan.threadGroupDimensions[0] > 0u &&
            plan.threadGroupDimensions[1] > 0u &&
            plan.threadGroupDimensions[2] > 0u) {
            return {
                static_cast<UINT>(plan.threadGroupDimensions[0]),
                static_cast<UINT>(plan.threadGroupDimensions[1]),
                static_cast<UINT>(plan.threadGroupDimensions[2]),
            };
        }
    }
    return {};
}

class RootSignatureCatalog {
public:
    struct DescriptorRangeInfo {
        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        UINT numDescriptors = 0u;
        UINT baseShaderRegister = 0u;
        UINT registerSpace = 0u;
        UINT offsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    };

    struct ParamInfo {
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        UINT num32BitValues = 0u;
        UINT numRanges = 0u;
        UINT tableDescriptorCount = 0u;
        bool tableHasUnboundedRange = false;
        std::vector<DescriptorRangeInfo> ranges;
        UINT shaderRegister=0, registerSpace=0;
        D3D12_SHADER_VISIBILITY visibility=D3D12_SHADER_VISIBILITY_ALL;
    };

    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        // A single immutable record owns both the physical parameter layout
        // and the exact serialized identity consumed by native PSO creation.
        std::vector<uint8_t> bytes;
        std::vector<ParamInfo> params;

        bool Accepts32BitConstants(UINT paramIndex, UINT num32BitValues, UINT destOffset) const noexcept;
        bool AcceptsDescriptorTable(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() &&
                   params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        }
        bool TableHasCbvRange(UINT paramIndex) const noexcept;
        UINT EstimateTableDescriptorCount(
            UINT paramIndex, UINT fallbackCount = 64u, UINT maxCount = 8192u) const noexcept;
        bool AcceptsRootCbv(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() && params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_CBV;
        }
        bool AcceptsRootSrv(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() && params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_SRV;
        }
        bool AcceptsRootUav(UINT paramIndex) const noexcept
        {
            return paramIndex < params.size() && params[paramIndex].type == D3D12_ROOT_PARAMETER_TYPE_UAV;
        }
        bool AllParamsSupportedForCompute() const noexcept;
    };

    HRESULT Register(
        ID3D12RootSignature* root,
        const void* blob,
        SIZE_T blobBytes,
        PFN_D3D12_CREATE_VERSIONED_ROOT_SIGNATURE_DESERIALIZER createVersionedDeserializer,
        PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER createDeserializer = nullptr) noexcept;
    std::shared_ptr<const Entry> Find(const void* root) const noexcept;
    void Clear() noexcept;

private:
    mutable std::mutex mutex_;
    std::unordered_map<const void*, std::shared_ptr<const Entry>> entries_;
};

struct ResolvedRootGpuVa {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVirtualAddress = 0ull;
    UINT64 remainingBytes = 0ull;
    D3D12_RESOURCE_DESC desc{};
    bool isUmaPoolBacked = false;
    // A failed lookup within a projection must not bind a separate UMA snapshot.
    bool hasProjectedBinding = false;
};

class UmaRootBufferPool {
public:
    static constexpr UINT64 kMinTileBytes = 64ull * 1024ull;
    static constexpr UINT64 kDefaultTileBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kDefaultMaxPoolBytes = 256ull * 1024ull * 1024ull;
    static constexpr UINT64 kCoherencyPageBytes = 4096ull;
    static constexpr UINT kCoherencyPageShift = 12u;
    static constexpr UINT64 kMaxCbvBytes = 65536ull;
    static constexpr UINT64 kMaxBoundsExpandBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPersistentStagingBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kCbvRingSegmentBytes = 8ull * 1024ull * 1024ull;
    static constexpr size_t kMinRetiredHoldCount = 64u;
    static constexpr size_t kMaxRetiredHoldCount = 256u;
    static constexpr UINT kMaxCoalesceSubRegions = 32u;

    struct Stats {
        UINT64 activeBuffers = 0ull;
        UINT64 activeBytes = 0ull;
        UINT64 hits = 0ull;
        UINT64 misses = 0ull;
        UINT64 initialUploads = 0ull;
        UINT64 evictions = 0ull;
        UINT64 virtualQueries = 0ull;
        UINT64 retiredBuffers = 0ull;
        UINT64 boundsRecoveries = 0ull;
        UINT64 cpuRefreshes = 0ull;
    };

    explicit UmaRootBufferPool(
        UINT64 tileBytes = kDefaultTileBytes, UINT64 maxPoolBytes = 0ull) noexcept;
    ~UmaRootBufferPool() noexcept;

    UINT64 TrimColdEntries(UINT64 nowMs, bool allocationFailed = false) noexcept;

    UmaRootBufferPool(const UmaRootBufferPool&) = delete;
    UmaRootBufferPool& operator=(const UmaRootBufferPool&) = delete;

    bool TryFastLookupTls(
        const void* registryKey, UINT64 registryEpoch, ID3D12Device* device, UINT64 titleVa,
        D3D12_ROOT_PARAMETER_TYPE paramType, UINT64 minRequiredBytes, ResolvedRootGpuVa& out) noexcept;
    bool Resolve(
        ID3D12Device* device, UINT64 titleVa, D3D12_ROOT_PARAMETER_TYPE paramType,
        ResolvedRootGpuVa& out, bool* outCreatedNew = nullptr) noexcept;
    bool ResolveWithBounds(
        const void* registryKey, UINT64 registryEpoch, ID3D12Device* device, UINT64 titleVa,
        D3D12_ROOT_PARAMETER_TYPE paramType, UINT64 minRequiredBytes, ResolvedRootGpuVa& out,
        bool* outCreatedNew = nullptr, bool* outBoundsRecovered = nullptr) noexcept;
    void Clear() noexcept;
    Stats GetStats() const noexcept;

private:
    struct UploadSlice { UINT64 offset = 0ull; UINT64 bytes = 0ull; };
    struct CommittedSubSpan { UINT64 offset = 0ull; UINT64 bytes = 0ull; };
    struct PoolEntryData;
    struct TlsSet;
    class OccupancyWriteLock;
    void PublishRuntimeOccupancyLocked() noexcept;
    struct AliasRange { UINT64 titleBase = 0ull; UINT64 sizeBytes = 0ull; UINT64 cpuBase = 0ull; };
    struct RetiredEntry { Microsoft::WRL::ComPtr<ID3D12Resource> resource; UINT64 sizeBytes = 0ull; };
    struct CbvSpanEntry {
        ID3D12Device* device = nullptr;
        UINT64 epoch = 0ull;
        UINT64 titleBase = 0ull;
        UINT64 cpuBase = 0ull;
        UINT64 sizeBytes = 0ull;
    };
    struct CbvRingCacheEntry {
        ID3D12Device* device = nullptr;
        UINT64 epoch = 0ull;
        UINT64 cpuVa = 0ull;
        UINT64 bytes = 0ull;
        UINT64 contentHash = 0ull;
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        UINT64 paddedBytes = 0ull;
        D3D12_RESOURCE_DESC desc{};
    };
    static constexpr size_t kCbvCacheSize = 64u;

    UINT64 ComputeSrvTileExtraTailBytes() const noexcept;
    UINT64 NextUseStamp() noexcept;
    UINT64 ComputeSrvMinLookaheadBytes() const noexcept;
    UINT64 ComputeMaxSpeculativeSrvMergeBytes() const noexcept;
    bool NeedsSpeculativeSrvExpand(
        const PoolEntryData& entry, UINT64 remainingBytes, UINT64 srvMinLookahead) const noexcept;
    static void LowerGpuWrittenOffset(PoolEntryData& entry, UINT64 newOffset) noexcept;
    static UINT64 ComputeCommittedBytesFromOffset(
        const PoolEntryData& entry, UINT64 offset, UINT64 maxEndOffset) noexcept;
    void RefreshCpuUpdatedSrvRange(
        ID3D12Device* device, PoolEntryData& entry, UINT64 startOffset, UINT64 maxExclusiveOffset) noexcept;
    bool TryLookupCbvSpanCache(
        ID3D12Device* device, UINT64 currentEpoch, UINT64 titleVa,
        UINT64& outCpuVa, UINT64& outCommittedEnd) noexcept;
    void RecordCbvSpanCache(
        ID3D12Device* device, UINT64 currentEpoch, UINT64 titleBase, UINT64 cpuBase, UINT64 sizeBytes) noexcept;
    bool ResolveCpuCbvFromUploadRing(
        ID3D12Device* device, UINT64 currentEpoch, UINT64 cpuVa, UINT64 cbvBytes, ResolvedRootGpuVa& out) noexcept;
    bool FinalizeExistingEntryHit(
        const void* registryKey, UINT64 registryEpoch, ID3D12Device* device, UINT64 titleVa, UINT64 cpuVa,
        D3D12_ROOT_PARAMETER_TYPE paramType, UINT64 currentEpoch, const std::shared_ptr<PoolEntryData>& sp,
        ResolvedRootGpuVa& out, bool publishAlias) noexcept;
    bool TryLookupByCpuVaShared(
        ID3D12Device* device, UINT64 cpuVa, bool needWritable, UINT64 minRequiredBytes,
        UINT64 currentEpoch, std::shared_ptr<PoolEntryData>& outEntry, UINT64 srvMinLookahead = 0ull) noexcept;
    bool TryFastLookupSharedEntry(
        ID3D12Device* device, UINT64 titleVa, bool needWritable, UINT64 minRequiredBytes,
        UINT64 alignMask, UINT64 currentEpoch, std::shared_ptr<PoolEntryData>& outEntry, UINT64& outCpuVa,
        UINT64 srvMinLookahead = 0ull) noexcept;
    void RecordAliasAndTls(
        const void* registryKey, UINT64 registryEpoch, ID3D12Device* device, UINT64 titleVa, UINT64 cpuVa,
        const std::shared_ptr<PoolEntryData>& sp, UINT64 currentEpoch, bool publishAlias = true) noexcept;
    void RetireEntryLocked(std::shared_ptr<PoolEntryData>&& victim) noexcept;
    void RetireAllEntriesLocked() noexcept;
    static void FillResolved(const PoolEntryData& entry, UINT64 cpuVa, ResolvedRootGpuVa& out) noexcept;
    bool EnsureUploadPipelineLocked(ID3D12Device* device) noexcept;
    bool EnsureStagingLocked(ID3D12Device* device, UINT64 requiredBytes) noexcept;
    bool UploadUmaSlices(
        ID3D12Device* device, ID3D12Resource* destBuffer,
        UINT64 chunkCpuBase, std::span<const UploadSlice> slices) noexcept;

    UINT64 tileBytes_ = kDefaultTileBytes;
    UINT64 maxPoolBytes_ = kDefaultMaxPoolBytes;
    bool hasExplicitCapacity_ = false;
    mutable std::shared_mutex mutex_;
    std::array<std::mutex, 64> creationLocks_;
    ID3D12Device* ownerDevice_ = nullptr;
    std::map<UINT64, std::shared_ptr<PoolEntryData>> entries_;
    std::map<UINT64, AliasRange> aliasRanges_;
    std::vector<RetiredEntry> retiredEntries_;
    UINT64 retiredBytes_ = 0ull;
    UINT64 totalBytes_ = 0ull;
    bool runtimePoolRegistered_ = false;
    struct PublishedOccupancy {
        UINT64 activeEntries = 0, activeBytes = 0, retiredEntries = 0, retiredBytes = 0;
    } published_; // only while holding mutex_
    std::atomic<UINT64> epoch_{1ull};
    std::atomic<UINT64> useSeq_{0ull};
    std::atomic<UINT64> lastColdTrimMs_{0ull};
    UINT64 nextColdTrimVa_ = 0ull; // Protected by mutex_; a key survives intervening mutations.
    std::atomic<UINT64> hits_{0ull};
    UINT64 misses_ = 0ull;
    UINT64 initialUploads_ = 0ull;
    UINT64 evictions_ = 0ull;
    std::atomic<UINT64> virtualQueries_{0ull};
    std::atomic<UINT64> boundsRecoveries_{0ull};
    std::atomic<UINT64> cpuRefreshes_{0ull};

    std::mutex cbvMutex_;
    std::array<CbvSpanEntry, kCbvCacheSize> cbvSpanCache_{};
    size_t cbvSpanCursor_ = 0u;
    std::array<CbvRingCacheEntry, kCbvCacheSize> cbvRingCache_{};
    Microsoft::WRL::ComPtr<ID3D12Device> cbvRingDevice_;
    Microsoft::WRL::ComPtr<ID3D12Resource> cbvRingBuffer_;
    void* cbvRingMapped_ = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS cbvRingGpuBase_ = 0ull;
    UINT64 cbvRingCapacity_ = 0ull;
    UINT64 cbvRingCursor_ = 0ull;
    D3D12_RESOURCE_DESC cbvRingDesc_{};
    std::vector<RetiredEntry> cbvRetiredSegments_;
    UINT64 cbvRetiredBytes_ = 0ull;

    std::mutex uploadMutex_;
    Microsoft::WRL::ComPtr<ID3D12Device> uploadDevice_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> uploadQueue_;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> uploadAllocator_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> uploadList_;
    Microsoft::WRL::ComPtr<ID3D12Fence> uploadFence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> uploadStaging_;
    void* uploadStagingMapped_ = nullptr;
    UINT64 uploadStagingCapacity_ = 0ull;
    UINT64 uploadFenceValue_ = 0ull;
    HANDLE uploadEvent_ = nullptr;
};

class ComputePipelineRegistry {
public:
    struct Pending;
    // A completed prewarm can be bound without ever waiting on its job.
    // Copies of one published entry share the first dispatch observation.
    struct FirstDispatch {
        std::atomic_flag recorded{};
        std::function<void()> note;
    };
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> translatedRoot;
        std::shared_ptr<const translated_shader_cache::TranslatedComputePlan> translatedPlan;
        // Only the title proxy owns this token. Recorded entries can outlive
        // it, but cannot satisfy a new bind at a recycled COM address.
        std::weak_ptr<const void> registration;
        std::shared_ptr<Pending> pending;
        bool pendingTranslation = false;
        bool unavailableTranslation = false;
        bool dropOnly = false;
        bool hasSynthesizedRoot = false;
        bool hasHash = false;
        std::array<unsigned char, 16> shaderHash{};
        ComputeBytecodeFormat format = ComputeBytecodeFormat::Invalid;
        ComputeTranslationDisposition disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        UINT creationSlot = 0u;
        // Original shader geometry, not the translated host plan's geometry.
        std::array<UINT, 3> guestThreadGroupDimensions{};
        ComputePsv0Counts psv0{};
        std::shared_ptr<FirstDispatch> firstDispatch;

        void NoteDispatch() const noexcept
        {
            if (firstDispatch && !firstDispatch->recorded.test(std::memory_order_relaxed) &&
                !firstDispatch->recorded.test_and_set(std::memory_order_relaxed))
                firstDispatch->note();
        }
    };

    HRESULT Register(
        const void* titlePipeline, std::shared_ptr<const Entry> entry, ComputePsv0Counts psv0 = {}) noexcept;
    std::shared_ptr<const Entry> Find(const void* titlePipeline) const noexcept;
    void Unregister(const void* titlePipeline) noexcept;

    // The job owns its terminal snapshot, never a pointer back to the
    // registry or proxy. One writer publishes to all concurrent consumers.
    struct Pending {
        std::function<void()> promote;
        std::shared_ptr<const Entry> ready;
        HRESULT status = E_PENDING;
        std::atomic<bool> done{false};

        HRESULT Wait() const noexcept
        {
            if (!done.load(std::memory_order_acquire)) {
                promote();
                done.wait(false, std::memory_order_acquire);
            }
            return status;
        }
    };

    UmaRootBufferPool& UmaRootBuffers() noexcept { return umaRootBufferPool_; }
    const UmaRootBufferPool& UmaRootBuffers() const noexcept { return umaRootBufferPool_; }
    void Clear() noexcept;

private:
    mutable std::mutex mutex_;
    std::unordered_map<const void*, std::shared_ptr<const Entry>> entries_;
    UmaRootBufferPool umaRootBufferPool_;
};

class StagedRootConstants {
public:
    // GDKX 261000 D3D12XBOX_ROOT_PARAMETER_MAX_INDEX = 127.
    // This is the title namespace, not the desktop root signature DWORD cost.
    static constexpr UINT kMaxParams = 128u;
    static constexpr UINT kMaxDwordsPerParam = D3D12_MAX_ROOT_COST;

    struct Slot {
        uint64_t writtenMask = 0u;
        std::array<UINT32, kMaxDwordsPerParam> values{};
    };
    static_assert(kMaxDwordsPerParam == 64u);

    HRESULT Stage(UINT paramIndex, std::span<const UINT32> src, UINT destOffset) noexcept
    {
        if (paramIndex >= kMaxParams || destOffset > kMaxDwordsPerParam ||
            src.size() > kMaxDwordsPerParam - destOffset) {
            return E_INVALIDARG;
        }
        if (src.empty()) return S_OK;
        Slot* slot = nullptr;
        if (paramIndex < inlineSlots_.size()) {
            slot = &inlineSlots_[paramIndex];
        } else {
            auto& entry = extendedSlots_[paramIndex - inlineSlots_.size()];
            if (!entry) entry.reset(new (std::nothrow) Slot{});
            if (!entry) return E_OUTOFMEMORY;
            slot = entry.get();
        }
        // The nonempty span check keeps the shift in [0, 63], including a full write.
        const uint64_t srcMask = UINT64_MAX >> (kMaxDwordsPerParam - src.size());
        slot->writtenMask |= srcMask << destOffset;
        std::memcpy(slot->values.data() + destOffset, src.data(), src.size_bytes());
        return S_OK;
    }

    bool TryGetPadded(UINT paramIndex, const UINT32*& outPtr, UINT& outStagedCount) const noexcept
    {
        const Slot* slot = FindSlot(paramIndex);
        if (!slot || slot->writtenMask == 0u) {
            outPtr = nullptr;
            outStagedCount = 0u;
            return false;
        }
        outPtr = slot->values.data();
        outStagedCount = static_cast<UINT>(std::bit_width(slot->writtenMask));
        return true;
    }

    bool TryGetWrittenDword(UINT paramIndex, UINT dword, UINT32& outValue) const noexcept
    {
        const Slot* slot = FindSlot(paramIndex);
        if (!slot || dword >= kMaxDwordsPerParam || (slot->writtenMask & (uint64_t{1} << dword)) == 0u) {
            return false;
        }
        outValue = slot->values[dword];
        return true;
    }

    void Reset() noexcept
    {
        inlineSlots_ = {};
        extendedSlots_ = {};
    }

private:
    const Slot* FindSlot(UINT paramIndex) const noexcept
    {
        if (paramIndex >= kMaxParams) return nullptr;
        return paramIndex < inlineSlots_.size() ? &inlineSlots_[paramIndex] :
            extendedSlots_[paramIndex - inlineSlots_.size()].get();
    }

    // Keep the common low slots allocation-free. High slots allocate only when
    // used, instead of multiplying the 64-DWORD matrix by four per command list.
    static constexpr UINT kInlineParams = 32u;
    std::array<Slot, kInlineParams> inlineSlots_{};
    std::array<std::unique_ptr<Slot>, kMaxParams - kInlineParams> extendedSlots_{};
};

using ResolveRootGpuVaFn = bool (*)(
    void* context,
    UINT64 titleVa,
    D3D12_ROOT_PARAMETER_TYPE paramType,
    ResolvedRootGpuVa& out) noexcept;

struct ComputeDispatchCountersSnapshot {
    UINT64 nativeDispatches = 0ull;
    UINT64 skippedMockPso = 0ull;
    UINT64 skippedMissingRootOrMismatch = 0ull;
    UINT64 skippedExtendedDisabled = 0ull;
    UINT64 skippedUnboundParam = 0ull;
    UINT64 skippedUnresolvedTable = 0ull;
    UINT64 skippedUnbackedRootVa = 0ull;
    UINT64 strictRejected = 0ull;
};

struct ComputeDispatchCounters {
    std::atomic<UINT64> nativeDispatches{0ull};
    std::atomic<UINT64> skippedMockPso{0ull};
    std::atomic<UINT64> skippedMissingRootOrMismatch{0ull};
    std::atomic<UINT64> skippedExtendedDisabled{0ull};
    std::atomic<UINT64> skippedUnboundParam{0ull};
    std::atomic<UINT64> skippedUnresolvedTable{0ull};
    std::atomic<UINT64> skippedUnbackedRootVa{0ull};
    std::atomic<UINT64> strictRejected{0ull};

    ComputeDispatchCountersSnapshot Snapshot() const noexcept
    {
        return ComputeDispatchCountersSnapshot{
            nativeDispatches.load(std::memory_order_relaxed),
            skippedMockPso.load(std::memory_order_relaxed),
            skippedMissingRootOrMismatch.load(std::memory_order_relaxed),
            skippedExtendedDisabled.load(std::memory_order_relaxed),
            skippedUnboundParam.load(std::memory_order_relaxed),
            skippedUnresolvedTable.load(std::memory_order_relaxed),
            skippedUnbackedRootVa.load(std::memory_order_relaxed),
            strictRejected.load(std::memory_order_relaxed),
        };
    }
};

inline ComputeDispatchCounters& GetComputeDispatchCounters() noexcept
{
    static ComputeDispatchCounters counters{};
    return counters;
}

struct TranslatedComputeDispatchCounters {
    std::atomic<UINT64> recorded{0ull};
    std::atomic<UINT64> skipped{0ull};
    std::atomic<UINT64> skipHeap{0ull};
    std::atomic<UINT64> skipUserData{0ull};
    std::atomic<UINT64> skipUdConst{0ull};
    std::atomic<UINT64> skipUdTableUnbound{0ull};
    std::atomic<UINT64> skipUdTableResolve{0ull};
    std::atomic<UINT64> skipUdTableHeapBound{0ull};
    std::atomic<UINT64> skipUdTableLimit{0ull};
    std::atomic<UINT64> skipRootDesc{0ull};
    std::atomic<UINT64> skipRootVa{0ull};
    std::atomic<UINT64> skipStride{0ull};
    std::atomic<UINT64> skipAlias{0ull};
    std::atomic<UINT64> skipSlotMemoryDirect{0ull};
    std::atomic<UINT64> skipSlotMemoryIndirect{0ull};
};

inline TranslatedComputeDispatchCounters& GetTranslatedComputeDispatchCounters() noexcept
{
    static TranslatedComputeDispatchCounters counters{};
    return counters;
}

class ComputeCommandRecording {
public:
    static constexpr UINT kMaxRootTables = D3D12_MAX_ROOT_COST;
    static constexpr UINT kMaxTitleRootParams = StagedRootConstants::kMaxParams;

    enum class DispatchOutcome {
        RecordedNative,
        StrictRejected,
    };

    struct DispatchReport {
        DispatchOutcome outcome = DispatchOutcome::StrictRejected;
        HRESULT status = E_FAIL;
        const char* reason = "uninitialized";
        UINT failedParamIndex = UINT_MAX;
        D3D12_ROOT_PARAMETER_TYPE failedParamType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        UINT64 failedTitleVa = 0ull;
        bool isSkipUnbound = false;
        bool isSkipRootVa = false;
        UINT effectiveGroupsX = 0u;
        UINT effectiveGroupsY = 0u;
        UINT effectiveGroupsZ = 0u;
        bool convertedThreadDimensions = false;
        bool boundUnleasedDirectViewTable = false;
    };

    void BindComputePipeline(
        std::shared_ptr<const ComputePipelineRegistry::Entry> entry,
        const void* titlePso) noexcept;
    void ClearActivePipeline() noexcept;
    void OnGraphicsPipelineBound() noexcept;
    void InvalidateDesktopPipeline() noexcept;
    // Native recording boundary: buffers decay to COMMON at submission, and
    // the next native command list must bind all of its own desktop state.
    void BeginNativeSegment() noexcept;

    // Called by the fast translated compute path after updating desktop state directly:
    // invalidates ComputeCommandRecording's own fallback cache without bumping desktopStateEpoch_
    // so consecutive fast translated dispatches keep their per-list bind filter warm.
    void NotifyFastTranslatedDesktopBind() noexcept;

    UINT64 DesktopStateEpoch() const noexcept { return desktopStateEpoch_; }

    struct StagedTableView {
        bool bound = false;
        UINT64 titleHandle = 0ull;
    };

    struct StagedRootDescView {
        bool bound = false;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 titleVa = 0ull;
    };

    StagedTableView GetStagedTable(UINT rootParamIndex) const noexcept;
    StagedRootDescView GetStagedRootDescriptor(UINT rootParamIndex) const noexcept;
    bool TryGetStagedConstantsPadded(UINT rootParamIndex, const UINT32*& outPtr, UINT& outCount) const noexcept;
    // A different guest root must prove each physical argument, including
    // words below a higher staged offset. A padded zero is not such proof.
    bool HasStagedConstant(UINT rootParamIndex, UINT dword) const noexcept
    {
        UINT32 ignored=0;
        return stagedConstants_.TryGetWrittenDword(rootParamIndex,dword,ignored);
    }
    bool HasAnyStagedRootBinding() const noexcept;

    bool PrepareTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        std::span<const translated_shader_cache::DesktopRootDescriptorBind> rootDescriptors,
        std::span<const ResolvedRootGpuVa> resolvedVas,
        std::array<ID3D12Resource*, kMaxRootTables>& outRestoreResources,
        UINT& outRestoreCount,
        bool& outAliasConflict) noexcept;

    D3D12_RESOURCE_STATES UmaPoolStateBeforeCopy(ID3D12Resource* resource) const noexcept;
    bool PrepareNativeGraphicsRead(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
        D3D12_RESOURCE_STATES readState) noexcept;
    void RestoreNativeGraphicsReads(ID3D12GraphicsCommandList* list) noexcept;

    void RestoreTranslatedUmaPoolBarriers(
        ID3D12GraphicsCommandList* desktop,
        const std::array<ID3D12Resource*, kMaxRootTables>& restoreResources,
        UINT restoreCount) noexcept;

    bool RetainExternalObject(IUnknown* obj) noexcept;

    // Both graphics and compute use the same immutable heap for this recording owner.
    ID3D12DescriptorHeap* AcquireFallbackSamplerHeap(ID3D12Device* device) noexcept
    {
        return fallbackSamplerHeap_.Acquire(device);
    }

    void BindComputeRootSignature(
        const void* titleRoot,
        std::shared_ptr<const RootSignatureCatalog::Entry> entry) noexcept;

    void StageDescriptorTable(UINT rootParamIndex, UINT64 baseDescriptor) noexcept;
    HRESULT StageRoot32BitConstant(UINT rootParamIndex, UINT srcData, UINT destOffset) noexcept;
    HRESULT StageRoot32BitConstants(UINT rootParamIndex, std::span<const UINT32> src, UINT destOffset) noexcept;
    void StageRootCbv(UINT rootParamIndex, UINT64 titleVa) noexcept;
    void StageRootSrv(UINT rootParamIndex, UINT64 titleVa) noexcept;
    void StageRootUav(UINT rootParamIndex, UINT64 titleVa) noexcept;

    const void* ActiveTitlePso() const noexcept { return activeTitlePso_; }
    const void* ActiveTitleRoot() const noexcept { return activeTitleRoot_; }
    const std::shared_ptr<const ComputePipelineRegistry::Entry>& ActivePso() const noexcept { return activePso_; }
    const std::shared_ptr<const RootSignatureCatalog::Entry>& ActiveRoot() const noexcept { return activeRootEntry_; }
    bool HasRetainedObjects() const noexcept
    {
        return !retainedObjects_.empty() || !trackedUmaPoolStates_.empty();
    }

    using RefreshTableUmaBuffersFn = HRESULT (*)(
        void* context,
        const ScarlettDescriptorBridge* descriptors,
        UINT64 titleHandle,
        UINT tableCount,
        const d3d12_internal::TableResourceAccessSummary* accessSummary,
        const ScarlettDescriptorBridge::DynamicTableLease* accessLease) noexcept;
    DispatchReport TryRecordNativeDispatch(
        std::vector<Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>>& recordingLeases,
        ID3D12GraphicsCommandList* desktop,
        const ScarlettDescriptorBridge* descriptors,
        std::span<ID3D12DescriptorHeap* const> activeDesktopHeaps,
        UINT threadGroupCountX,
        UINT threadGroupCountY,
        UINT threadGroupCountZ,
        ResolveRootGpuVaFn resolveRootVa,
        void* resolveRootVaContext,
        UmaRootBufferPool* umaFallbackPool = nullptr,
        RefreshTableUmaBuffersFn refreshTableUmaBuffers = nullptr,
        void* refreshTableUmaBuffersContext = nullptr,
        UINT dispatchFlags = 0u) noexcept;

    void AppendSubmissionObjects(std::vector<IUnknown*>& keepAlive) const;

    // Release list-held dynamic descriptor table leases once ExecuteCommandLists
    // has transferred ownership into the submission fence keep-alive batch.
    void MoveSegmentReferencesTo(ComputeCommandRecording& sealed) noexcept;

    // Detach retained COM references from a closed, allocator-reset command list
    // so they can be released outside locks without waiting for list->Reset().
    void DetachRetainedObjects(std::vector<Microsoft::WRL::ComPtr<IUnknown>>& outObjects) noexcept;

    void ClearBindings() noexcept;
    void Reset() noexcept;

private:
    struct StagedTable {
        bool bound = false;
        bool dirty = false;
        UINT64 titleHandle = 0ull;
    };

    struct StagedRootDescriptor {
        bool bound = false;
        bool dirty = false;
        D3D12_ROOT_PARAMETER_TYPE type = D3D12_ROOT_PARAMETER_TYPE_CBV;
        UINT64 titleVa = 0ull;
    };

    struct TrackedUmaPoolState {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };

    static Microsoft::WRL::ComPtr<ID3D12Resource> CreateTransientReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 widthBytes) noexcept;

    Microsoft::WRL::ComPtr<ID3D12Resource> EnsureReusableReadShadowBuffer(
        ID3D12GraphicsCommandList* desktop,
        UINT64 requiredBytes) noexcept;

    bool RetainObject(IUnknown* obj) noexcept;

    std::shared_ptr<const ComputePipelineRegistry::Entry> activePso_;
    const void* activeTitlePso_ = nullptr;
    std::shared_ptr<const RootSignatureCatalog::Entry> activeRootEntry_;
    const void* activeTitleRoot_ = nullptr;
    std::array<StagedTable, kMaxTitleRootParams> stagedTables_{};
    StagedRootConstants stagedConstants_{};
    std::array<bool, kMaxRootTables> stagedConstantsDirty_{};
    std::array<StagedRootDescriptor, kMaxTitleRootParams> stagedRootDescriptors_{};
    std::array<D3D12_GPU_VIRTUAL_ADDRESS, kMaxRootTables> lastDesktopRootGpuVas_{};
    ID3D12PipelineState* lastDesktopPso_ = nullptr;
    ID3D12RootSignature* lastDesktopRoot_ = nullptr;
    bool rootNeedsRebind_ = false;
    UINT64 desktopStateEpoch_ = 0ull;
    FallbackSamplerHeapCache fallbackSamplerHeap_;
    RecordingPointerSet<IUnknown> retainedIndex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> transientReadShadowBuffer_;
    UINT64 transientReadShadowBytes_ = 0ull;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> retainedObjects_;
    std::vector<TrackedUmaPoolState> trackedUmaPoolStates_;
    // Per-draw read states override the compute state until post-draw.
    std::vector<TrackedUmaPoolState> graphicsReads_;
};

static_assert(std::is_standard_layout_v<ComputeCommandRecording>);

} // namespace pc_compat::scarlett_compute
