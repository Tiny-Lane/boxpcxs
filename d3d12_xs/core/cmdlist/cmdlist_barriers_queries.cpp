// Command-list barrier translation, query/timestamp/frame-value recording,
// and render-target, depth-stencil, UAV clear, shading-rate, and discard recording.

#include "cmdlist_core_internal.h"
#include "cmdlist_barriers_state.h"
#include "../gpu_pass_profiler.h"
#include "../queue_state/queue_state_internal.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_resource_bridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

using namespace cmdlist_telemetry;
using namespace cmdlist_support;
using namespace cmdlist_core_detail;

namespace {

bool SameDeviceChildPtr(
    ID3D12Device* expectedDevice,
    ComPtr<IUnknown>& expectedIdentity,
    ID3D12DeviceChild* child) noexcept
{
    if (!expectedDevice || !child) {
        return false;
    }
    ComPtr<ID3D12Device> owner;
    if (FAILED(child->GetDevice(IID_PPV_ARGS(owner.GetAddressOf())))) {
        return false;
    }
    if (owner.Get() == expectedDevice) {
        return true;
    }
    if (!expectedIdentity &&
        FAILED(expectedDevice->QueryInterface(IID_PPV_ARGS(expectedIdentity.GetAddressOf())))) {
        return false;
    }
    ComPtr<IUnknown> ownerIdentity;
    return SUCCEEDED(owner.As(&ownerIdentity)) && ownerIdentity.Get() == expectedIdentity.Get();
}

// Device-trust hint only: a hit proves the resource was retained within the
// last 8 entries, so the slow barrier path may skip device revalidation when
// trustRecentRetainedDevice is set. It never decides whether to append;
// RetainTransferResourceDedup performs the full uniqueness scan.
bool IsRecentlyRetainedResource(
    const std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* native) noexcept
{
    constexpr size_t kWindow = 8u;
    const size_t n = retained.size();
    const size_t start = n > kWindow ? (n - kWindow) : 0u;
    for (size_t i = n; i > start; --i) {
        if (retained[i - 1u].Get() == native) {
            return true;
        }
    }
    return false;
}

enum class BarrierTranslateStatus : uint8_t {
    Keep,
    SkipLazy,
    Error,
};

BarrierTranslateStatus TranslateBarrierResourceFast(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource*& resource,
    bool allowNull,
    ID3D12Device*& expectedDevice,
    ComPtr<ID3D12Device>& fetchedListDevice,
    ComPtr<IUnknown>& expectedDeviceIdentity,
    bool trustRecentRetainedDevice,
    HRESULT& outHr) noexcept
{
    outHr = S_OK;
    if (!resource) {
        if (allowNull) {
            return BarrierTranslateStatus::Keep;
        }
        outHr = E_INVALIDARG;
        return BarrierTranslateStatus::Error;
    }
    ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
    if (!unwrapped) {
        return BarrierTranslateStatus::SkipLazy;
    }
    auto* const resEntry = side ? side->FindVerifiedResource(unwrapped) : nullptr;
    if (resEntry && resEntry->retainedInTransfer) {
        resource = unwrapped;
        return BarrierTranslateStatus::Keep;
    }
    const bool recentRetained = IsRecentlyRetainedResource(self->transferResources, unwrapped);
    const bool skipDeviceCheck =
        resEntry != nullptr || (recentRetained && trustRecentRetainedDevice);
    if (!skipDeviceCheck) {
        if (!expectedDevice) {
            if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedListDevice.GetAddressOf())))) {
                outHr = E_INVALIDARG;
                return BarrierTranslateStatus::Error;
            }
            expectedDevice = fetchedListDevice.Get();
        }
        if (!SameDeviceChildPtr(expectedDevice, expectedDeviceIdentity, unwrapped)) {
            outHr = E_INVALIDARG;
            return BarrierTranslateStatus::Error;
        }
    }
    if (!RetainTransferResourceDedup(*self, unwrapped)) {
        outHr = E_OUTOFMEMORY;
        return BarrierTranslateStatus::Error;
    }
    if (side) {
        side->dirtyFlags |= kDirtyTransfers;
        side->RecordVerifiedResource(unwrapped, nullptr, true);
    }
    resource = unwrapped;
    return BarrierTranslateStatus::Keep;
}

__declspec(noinline) HRESULT ValidateClearViewSlow(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    const pc_compat::ScarlettClearView& view,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    if (GetCachedListType(self) != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        !view.resource || !view.heap || !view.handle.ptr) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> fetchedDevice;
    ID3D12Device* expectedDevice = self->cachedDesktopDevice.Get();
    if (!expectedDevice) {
        const HRESULT devHr = self->desktop->GetDevice(IID_PPV_ARGS(fetchedDevice.GetAddressOf()));
        if (FAILED(devHr)) {
            return devHr;
        }
        expectedDevice = fetchedDevice.Get();
    }
    ComPtr<IUnknown> expectedIdentity;

    UINT numDescriptors = 0u;
    SIZE_T cpuStart = 0u;
    const auto* cachedHeap = side ? side->FindVerifiedHeap(view.heap.Get(), type) : nullptr;
    if (cachedHeap) {
        numDescriptors = cachedHeap->numDescriptors;
        cpuStart = cachedHeap->cpuStart;
    } else {
        const auto heapDesc = view.heap->GetDesc();
        if (heapDesc.Type != type || heapDesc.Flags != D3D12_DESCRIPTOR_HEAP_FLAG_NONE) {
            return E_INVALIDARG;
        }
        if (!SameDeviceChildPtr(expectedDevice, expectedIdentity, view.heap.Get())) {
            return E_INVALIDARG;
        }
        numDescriptors = heapDesc.NumDescriptors;
        cpuStart = view.heap->GetCPUDescriptorHandleForHeapStart().ptr;
        if (side) {
            side->RecordVerifiedHeap(view.heap.Get(), type, numDescriptors, cpuStart);
        }
    }

    UINT stride = 0u;
    if (side) {
        UINT& cachedStride = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
            ? side->cachedRtvStride : side->cachedDsvStride;
        if (cachedStride == 0u) {
            cachedStride = expectedDevice->GetDescriptorHandleIncrementSize(type);
        }
        stride = cachedStride;
    } else {
        stride = expectedDevice->GetDescriptorHandleIncrementSize(type);
    }
    if (!cpuStart || !stride || view.handle.ptr < cpuStart ||
        (view.handle.ptr - cpuStart) % stride != 0u ||
        (view.handle.ptr - cpuStart) / stride >= numDescriptors) {
        return E_INVALIDARG;
    }

    auto* resEntry = side ? side->FindVerifiedResource(view.resource.Get()) : nullptr;
    if (!resEntry) {
        if (!SameDeviceChildPtr(expectedDevice, expectedIdentity, view.resource.Get())) {
            return E_INVALIDARG;
        }
        resourceDesc = view.resource->GetDesc();
        if (side) {
            side->RecordVerifiedResource(view.resource.Get(), &resourceDesc);
        }
    } else if (!resEntry->hasDesc) {
        resourceDesc = view.resource->GetDesc();
        resEntry->desc = resourceDesc;
        resEntry->hasDesc = true;
        resEntry->isBuffer = (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
    } else {
        resourceDesc = resEntry->desc;
    }

    const auto requiredFlag = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if ((resourceDesc.Flags & requiredFlag) == 0) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
            resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    } else if (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        resourceDesc.MipLevels > 0 && view.mipSlice >= resourceDesc.MipLevels) {
        return E_INVALIDARG;
    }
    return S_OK;
}

inline HRESULT ValidateClearViewFast(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    const pc_compat::ScarlettClearView& view,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    D3D12_RESOURCE_DESC& resourceDesc) noexcept
{
    if (side && side->hasListType && side->listType == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        view.resource && view.heap && view.handle.ptr) {
        const UINT stride = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
            ? side->cachedRtvStride : side->cachedDsvStride;
        const auto* cachedHeap = side->FindVerifiedHeap(view.heap.Get(), type);
        const auto* cachedRes = side->FindVerifiedResource(view.resource.Get());
        if (stride != 0u && cachedHeap && cachedRes && cachedRes->hasDesc) {
            const SIZE_T cpuStart = cachedHeap->cpuStart;
            if (!cpuStart || view.handle.ptr < cpuStart ||
                (view.handle.ptr - cpuStart) % stride != 0u ||
                (view.handle.ptr - cpuStart) / stride >= cachedHeap->numDescriptors) {
                return E_INVALIDARG;
            }
            resourceDesc = cachedRes->desc;
            const auto requiredFlag = (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
                ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            if ((resourceDesc.Flags & requiredFlag) == 0) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
                if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D &&
                    resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
                    return DXGI_ERROR_UNSUPPORTED;
                }
            } else if (resourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            if (resourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
                resourceDesc.MipLevels > 0 && view.mipSlice >= resourceDesc.MipLevels) {
                return E_INVALIDARG;
            }
            return S_OK;
        }
    }
    return ValidateClearViewSlow(self, side, view, type, resourceDesc);
}

bool ShouldConvertLegacyTransitionForCommonInvariant(
    CommandListCoreSideState* side,
    ID3D12Resource* unwrapped,
    const D3D12_RESOURCE_BARRIER& barrier,
    bool isBuffer) noexcept
{
    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !unwrapped) {
        return false;
    }
    // In TranslatedOnlyMode, keep DEFAULT/CUSTOM buffers in COMMON (relying on
    // D3D12 implicit promotion + ExecuteCommandLists decay + UAV ordering) and
    // let the command-list tracker manage temporary states of tagged textures
    // independently of the title's transitions. The caller passes isBuffer
    // derived from the one cached description it already obtained for the
    // UAV/depth-stencil judgements, so this predicate adds no lookup here.
    if (isBuffer) {
        return true;
    }
    return HasClearRestoreCommonTag(unwrapped, side);
}

enum class TransitionBarrierAction : uint8_t {
    Forward,
    Skip,
    ConvertToTargetedUav,
    ConvertToGlobalUav,
};

bool EnsureResourceDescCached(
    ID3D12Resource* resource, CommandListCoreSideState* side, D3D12_RESOURCE_DESC& outDesc) noexcept
{
    outDesc = {};
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->hasDesc) {
        outDesc = meta->desc;
        return true;
    }
    outDesc = resource->GetDesc();
    if (meta) {
        meta->desc = outDesc;
        meta->hasDesc = true;
        meta->isBuffer = (outDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
    }
    return true;
}

bool ResourceAllowsUavCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    D3D12_RESOURCE_DESC desc{};
    return EnsureResourceDescCached(resource, side, desc) &&
           (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
}

bool IsDepthStencilResourceCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    D3D12_RESOURCE_DESC desc{};
    return EnsureResourceDescCached(resource, side, desc) &&
           (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
}

struct BarrierNormAtomics {
    std::atomic<UINT64> widenedSyncNone{0ull};
    std::atomic<UINT64> strippedExtraSyncAll{0ull};
    std::atomic<UINT64> normalizedSplitBarriers{0ull};
    std::atomic<UINT64> remappedDepthUavLayouts{0ull};
    std::atomic<UINT64> coalescedBarriers{0ull};
    std::atomic<UINT64> externalPassAcquires{0ull};
    std::atomic<UINT64> externalPassRestores{0ull};
};

BarrierNormAtomics g_barrierNormAtomics{};
fixed_function_state::FixedFunctionDedupAtomics g_fixedFunctionDedupAtomics{};

struct BarrierCoalesceProfileAtomics {
    static constexpr size_t kExactBuckets = 65u;  // exact batch sizes 0..64
    static constexpr size_t kCoarseBuckets = 8u;  // <=96, <=128, <=192, <=256, <=512, <=1024, <=2048, >2048
    static constexpr size_t kTotalBuckets = kExactBuckets + kCoarseBuckets;

    std::atomic<UINT64> batchCount{0ull};
    std::atomic<UINT64> totalInputBarriers{0ull};
    std::atomic<UINT64> totalOutputBarriers{0ull};
    std::atomic<UINT64> totalCoalesced{0ull};
    std::atomic<UINT64> totalComparisons{0ull};
    std::atomic<UINT64> maxComparisons{0ull};
    std::atomic<UINT64> totalTicks{0ull};
    std::atomic<UINT32> maxBatchSize{0u};
    std::array<std::atomic<UINT64>, kTotalBuckets> sizeBuckets{};
};

BarrierCoalesceProfileAtomics g_barrierCoalesceProfRb{};
BarrierCoalesceProfileAtomics g_barrierCoalesceProfBx{};

inline size_t BarrierBatchSizeToBucket(size_t count) noexcept
{
    if (count < BarrierCoalesceProfileAtomics::kExactBuckets) {
        return count;
    }
    if (count <= 96u) return 65u;
    if (count <= 128u) return 66u;
    if (count <= 192u) return 67u;
    if (count <= 256u) return 68u;
    if (count <= 512u) return 69u;
    if (count <= 1024u) return 70u;
    if (count <= 2048u) return 71u;
    return 72u;
}

inline UINT32 BarrierBucketUpperBound(size_t bucket) noexcept
{
    if (bucket < BarrierCoalesceProfileAtomics::kExactBuckets) {
        return static_cast<UINT32>(bucket);
    }
    switch (bucket) {
    case 65u: return 96u;
    case 66u: return 128u;
    case 67u: return 192u;
    case 68u: return 256u;
    case 69u: return 512u;
    case 70u: return 1024u;
    case 71u: return 2048u;
    default:  return UINT32_MAX;
    }
}

template <class T>
inline void AtomicFetchMaxRelaxed(std::atomic<T>& target, T candidate) noexcept
{
    T current = target.load(std::memory_order_relaxed);
    while (candidate > current &&
           !target.compare_exchange_weak(
               current, candidate, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void RecordBarrierCoalesceHistogramSample(
    BarrierCoalesceProfileAtomics& prof,
    size_t inputCount,
    size_t outputCount,
    size_t coalescedCount,
    size_t comparisons,
    UINT64 ticks) noexcept
{
    prof.batchCount.fetch_add(1ull, std::memory_order_relaxed);
    prof.totalInputBarriers.fetch_add(
        static_cast<UINT64>(inputCount), std::memory_order_relaxed);
    prof.totalOutputBarriers.fetch_add(
        static_cast<UINT64>(outputCount), std::memory_order_relaxed);
    if (coalescedCount != 0u) {
        prof.totalCoalesced.fetch_add(
            static_cast<UINT64>(coalescedCount), std::memory_order_relaxed);
    }
    prof.totalComparisons.fetch_add(
        static_cast<UINT64>(comparisons), std::memory_order_relaxed);
    prof.totalTicks.fetch_add(ticks, std::memory_order_relaxed);
    const UINT32 clampedSize = (inputCount > static_cast<size_t>(UINT32_MAX))
        ? UINT32_MAX
        : static_cast<UINT32>(inputCount);
    AtomicFetchMaxRelaxed(prof.maxBatchSize, clampedSize);
    AtomicFetchMaxRelaxed(prof.maxComparisons, static_cast<UINT64>(comparisons));
    prof.sizeBuckets[BarrierBatchSizeToBucket(inputCount)].fetch_add(
        1ull, std::memory_order_relaxed);
}

void RecordNormalizedPairTelemetry(const barrier_contract::NormalizedBarrierPair& pair) noexcept
{
    if (pair.before.widenedSyncNone || pair.after.widenedSyncNone) {
        g_barrierNormAtomics.widenedSyncNone.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (pair.before.strippedExtraSyncAllBits || pair.after.strippedExtraSyncAllBits) {
        g_barrierNormAtomics.strippedExtraSyncAll.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (pair.splitKind != barrier_contract::EnhancedSplitKind::None ||
        pair.collapsedDoubleSplit ||
        pair.before.strippedMalformedSplitBits ||
        pair.after.strippedMalformedSplitBits) {
        g_barrierNormAtomics.normalizedSplitBarriers.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (pair.before.remappedDepthUavLayout || pair.after.remappedDepthUavLayout) {
        g_barrierNormAtomics.remappedDepthUavLayouts.fetch_add(1ull, std::memory_order_relaxed);
    }
}

class CmdListBarrierSideRegistry {
public:
    static constexpr size_t kMaxTrackedLists = 512u;

    struct StatefulResourceRecord {
        ID3D12Resource* native = nullptr;
        UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        bool splitInFlight = false;
    };

    struct ListEntry {
        UINT64 bindingIdentity = 0ull;
        UINT64 recordingGeneration = 0ull;
        ID3D12GraphicsCommandList* nativeList = nullptr;
        UINT64 clobberEpoch = 0ull;
        UINT64 lastAccessTick = 0ull;
        std::vector<StatefulResourceRecord> statefulResources;
    };

    static CmdListBarrierSideRegistry& Instance() noexcept
    {
        static CmdListBarrierSideRegistry s_instance;
        return s_instance;
    }

    void NoteTransition(
        const ScarlettCommandList& list,
        ID3D12Resource* nativeRes,
        UINT subresource,
        D3D12_RESOURCE_STATES stateAfter,
        D3D12_RESOURCE_BARRIER_FLAGS flags) noexcept
    {
        if (!nativeRes) {
            return;
        }
        const bool isBeginSplit = (flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
        AcquireSRWLockExclusive(&lock_);
        try {
            ListEntry& entry = FindOrCreateLocked(list);
            SyncGenerationLocked(entry, list);
            if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                auto& recs = entry.statefulResources;
                recs.erase(
                    std::remove_if(recs.begin(), recs.end(),
                                   [nativeRes](const StatefulResourceRecord& r) noexcept {
                                       return r.native == nativeRes;
                                   }),
                    recs.end());
                recs.push_back(StatefulResourceRecord{
                    nativeRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, stateAfter, isBeginSplit});
            } else {
                bool updated = false;
                for (auto& rec : entry.statefulResources) {
                    if (rec.native == nativeRes && rec.subresource == subresource) {
                        rec.state = stateAfter;
                        rec.splitInFlight = isBeginSplit;
                        updated = true;
                        break;
                    }
                }
                if (!updated) {
                    entry.statefulResources.push_back(StatefulResourceRecord{
                        nativeRes, subresource, stateAfter, isBeginSplit});
                }
            }
        } catch (...) {
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    bool QueryStateful(
        const ScarlettCommandList& list,
        ID3D12Resource* nativeRes,
        UINT subresource,
        D3D12_RESOURCE_STATES& outState,
        bool& outSplitInFlight,
        bool& outHasMixedSubresources) noexcept
    {
        outHasMixedSubresources = false;
        if (!nativeRes) {
            return false;
        }
        bool found = false;
        AcquireSRWLockShared(&lock_);
        if (const ListEntry* entry = FindLocked(list.bindingIdentity)) {
            if (entry->recordingGeneration == list.recordingGeneration &&
                entry->nativeList == list.desktop.Get()) {
                const StatefulResourceRecord* allRec = nullptr;
                const StatefulResourceRecord* exactRec = nullptr;
                const StatefulResourceRecord* firstSubRec = nullptr;
                bool anySubRec = false;
                bool anySubSplit = false;
                for (const auto& rec : entry->statefulResources) {
                    if (rec.native != nativeRes) {
                        continue;
                    }
                    if (rec.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                        allRec = &rec;
                    } else {
                        anySubRec = true;
                        if (!firstSubRec) {
                            firstSubRec = &rec;
                        }
                        if (rec.splitInFlight) {
                            anySubSplit = true;
                        }
                        if (rec.subresource == subresource) {
                            exactRec = &rec;
                        }
                    }
                }
                if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                    if (anySubRec) {
                        outHasMixedSubresources = true;
                        outState = allRec ? allRec->state : firstSubRec->state;
                        outSplitInFlight = anySubSplit || (allRec && allRec->splitInFlight);
                        found = true;
                    } else if (allRec) {
                        outState = allRec->state;
                        outSplitInFlight = allRec->splitInFlight;
                        found = true;
                    }
                } else {
                    outHasMixedSubresources = anySubRec;
                    if (exactRec) {
                        outState = exactRec->state;
                        outSplitInFlight = exactRec->splitInFlight;
                        found = true;
                    } else if (allRec) {
                        outState = allRec->state;
                        outSplitInFlight = allRec->splitInFlight;
                        found = true;
                    }
                }
            }
        }
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    void EraseStateful(
        const ScarlettCommandList& list, ID3D12Resource* nativeRes, UINT subresource) noexcept
    {
        if (!nativeRes) {
            return;
        }
        AcquireSRWLockExclusive(&lock_);
        if (ListEntry* entry = FindMutableLocked(list.bindingIdentity)) {
            if (entry->recordingGeneration == list.recordingGeneration &&
                entry->nativeList == list.desktop.Get()) {
                auto& recs = entry->statefulResources;
                recs.erase(
                    std::remove_if(recs.begin(), recs.end(),
                                   [nativeRes, subresource](const StatefulResourceRecord& r) noexcept {
                                       return r.native == nativeRes &&
                                              (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                                               r.subresource == subresource);
                                   }),
                    recs.end());
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void ResetStateful(const ScarlettCommandList& list) noexcept
    {
        AcquireSRWLockExclusive(&lock_);
        if (ListEntry* entry = FindMutableLocked(list.bindingIdentity)) {
            entry->statefulResources.clear();
            entry->recordingGeneration = list.recordingGeneration;
            entry->nativeList = list.desktop.Get();
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    UINT64 BumpClobberEpoch(const ScarlettCommandList& list) noexcept
    {
        UINT64 epoch = 0ull;
        AcquireSRWLockExclusive(&lock_);
        try {
            ListEntry& entry = FindOrCreateLocked(list);
            SyncGenerationLocked(entry, list);
            ++entry.clobberEpoch;
            epoch = entry.clobberEpoch;
        } catch (...) {
            epoch = 1ull;
        }
        ReleaseSRWLockExclusive(&lock_);
        return epoch;
    }

    UINT64 QueryClobberEpoch(const ScarlettCommandList& list) noexcept
    {
        UINT64 epoch = 0ull;
        AcquireSRWLockShared(&lock_);
        if (const ListEntry* entry = FindLocked(list.bindingIdentity)) {
            epoch = entry->clobberEpoch;
        }
        ReleaseSRWLockShared(&lock_);
        return epoch;
    }

private:
    const ListEntry* FindLocked(UINT64 id) const noexcept
    {
        for (const auto& e : entries_) {
            if (e.bindingIdentity == id) {
                return &e;
            }
        }
        return nullptr;
    }

    ListEntry* FindMutableLocked(UINT64 id) noexcept
    {
        for (auto& e : entries_) {
            if (e.bindingIdentity == id) {
                e.lastAccessTick = ++accessTick_;
                return &e;
            }
        }
        return nullptr;
    }

    ListEntry& FindOrCreateLocked(const ScarlettCommandList& list)
    {
        if (ListEntry* existing = FindMutableLocked(list.bindingIdentity)) {
            return *existing;
        }
        if (entries_.size() < kMaxTrackedLists) {
            entries_.push_back(ListEntry{
                list.bindingIdentity, list.recordingGeneration, list.desktop.Get(),
                0ull, ++accessTick_, {}});
            return entries_.back();
        }
        size_t victim = 0u;
        for (size_t i = 1u; i < entries_.size(); ++i) {
            if (entries_[i].lastAccessTick < entries_[victim].lastAccessTick) {
                victim = i;
            }
        }
        entries_[victim] = ListEntry{
            list.bindingIdentity, list.recordingGeneration, list.desktop.Get(),
            0ull, ++accessTick_, {}};
        return entries_[victim];
    }

    static void SyncGenerationLocked(ListEntry& entry, const ScarlettCommandList& list) noexcept
    {
        if (entry.recordingGeneration != list.recordingGeneration ||
            entry.nativeList != list.desktop.Get()) {
            entry.statefulResources.clear();
            entry.recordingGeneration = list.recordingGeneration;
            entry.nativeList = list.desktop.Get();
        }
    }

    mutable SRWLOCK lock_ = SRWLOCK_INIT;
    UINT64 accessTick_ = 0ull;
    std::vector<ListEntry> entries_;
};

bool NeedsUavBarrierForCommonInvariantTransition(
    bool isBuffer,
    D3D12_RESOURCE_STATES rawBefore,
    D3D12_RESOURCE_STATES rawAfter) noexcept
{
    if (((rawBefore | rawAfter) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0) {
        return true;
    }
    constexpr uint32_t kShaderReadStates =
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    if (isBuffer &&
        (rawBefore & D3D12_RESOURCE_STATE_COPY_DEST) != 0 &&
        (static_cast<uint32_t>(rawAfter) & kShaderReadStates) != 0u) {
        return true;
    }
    return false;
}

void InvalidateAliasSourceForBarrier(const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (!aliases.HasActiveTwins()) return;
    if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
        if (barrier.UAV.pResource) {
            aliases.MarkSourceWritten(barrier.UAV.pResource);
        } else {
            aliases.MarkAllActiveSourcesWritten();
        }
    } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
               (barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) == 0) {
        constexpr auto writeStates = D3D12_RESOURCE_STATE_RENDER_TARGET |
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_DEPTH_WRITE |
            D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST;
        if ((barrier.Transition.StateBefore & writeStates) != 0) {
            aliases.MarkSourceWritten(barrier.Transition.pResource);
        }
    }
}

void NoteMappedTextureReadbackBarrierWrite(
    ScarlettCommandList* self, const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    // A barrier is not proof that COPY wrote the mapped subresource.
    if (!self || self->titleListType == D3D12_COMMAND_LIST_TYPE_COPY ||
        !pc_compat::MappedTextureReadbackHub::HasEnrolledTextures()) {
        return;
    }
    if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        constexpr auto kTexWriteStates =
            D3D12_RESOURCE_STATE_RENDER_TARGET |
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
            D3D12_RESOURCE_STATE_COPY_DEST |
            D3D12_RESOURCE_STATE_RESOLVE_DEST;
        if (((barrier.Transition.StateBefore | barrier.Transition.StateAfter) & kTexWriteStates) != 0) {
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                self->mappedTexReadbackWrites, barrier.Transition.pResource);
        }
    } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && barrier.UAV.pResource) {
        pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
            self->mappedTexReadbackWrites, barrier.UAV.pResource);
    }
}

TransitionBarrierAction ClassifyAndSanitizeTransitionBarrier(
    CommandListCoreSideState* side,
    ID3D12Resource* unwrapped,
    D3D12_COMMAND_LIST_TYPE listType,
    D3D12_RESOURCE_BARRIER& barrier,
    bool* outNeedsTwinGlobalUav = nullptr) noexcept
{
    if (outNeedsTwinGlobalUav) {
        *outNeedsTwinGlobalUav = false;
    }
    if (!unwrapped || IsUploadOrReadbackHeapResource(unwrapped, side)) {
        return TransitionBarrierAction::Skip;
    }
    const D3D12_RESOURCE_STATES rawBefore = barrier.Transition.StateBefore;
    const D3D12_RESOURCE_STATES rawAfter = barrier.Transition.StateAfter;
    if (rawBefore == rawAfter) {
        return TransitionBarrierAction::Skip;
    }
    barrier.Flags = SanitizeDesktopBarrierFlags(barrier.Type, barrier.Flags);
    const bool isBeginSplitFlag = (barrier.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
    // One verified-description lookup serves the UAV, depth-stencil and
    // buffer judgements below instead of repeating the linear cache scan
    // for each of them (and again inside the common-invariant branch).
    D3D12_RESOURCE_DESC desc{};
    const bool hasDesc = EnsureResourceDescCached(unwrapped, side, desc);
    const bool allowsUav = hasDesc &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const bool isDepthStencil = hasDesc &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const bool isBuf = hasDesc && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    if (ShouldConvertLegacyTransitionForCommonInvariant(side, unwrapped, barrier, isBuf)) {
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY ||
            isBeginSplitFlag ||
            !NeedsUavBarrierForCommonInvariantTransition(isBuf, rawBefore, rawAfter)) {
            return TransitionBarrierAction::Skip;
        }
        if (allowsUav) {
            return TransitionBarrierAction::ConvertToTargetedUav;
        }
        // A resource without ALLOW_UNORDERED_ACCESS cannot be written as a native UAV;
        // only order when rawBefore may have produced data via COPY_DEST or shadowed UAV.
        constexpr auto kPriorWriteStates =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS | D3D12_RESOURCE_STATE_COPY_DEST;
        return ((rawBefore & kPriorWriteStates) != 0)
            ? TransitionBarrierAction::ConvertToGlobalUav
            : TransitionBarrierAction::Skip;
    }
    const D3D12_RESOURCE_STATES listSanBefore = SanitizeDesktopResourceStates(rawBefore, listType);
    const D3D12_RESOURCE_STATES listSanAfter = SanitizeDesktopResourceStates(rawAfter, listType);
    const D3D12_RESOURCE_STATES sanBefore = barrier_contract::SanitizeLegacyStateForResourceFlags(
        listSanBefore, isDepthStencil, allowsUav);
    const D3D12_RESOURCE_STATES sanAfter = barrier_contract::SanitizeLegacyStateForResourceFlags(
        listSanAfter, isDepthStencil, allowsUav);
    const bool strippedTwinUav =
        (isDepthStencil || !allowsUav) &&
        (((rawBefore | rawAfter) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0);
    if (strippedTwinUav && isDepthStencil) {
        g_barrierNormAtomics.remappedDepthUavLayouts.fetch_add(1ull, std::memory_order_relaxed);
    }
    barrier.Transition.StateBefore = sanBefore;
    barrier.Transition.StateAfter = sanAfter;
    if (sanBefore == sanAfter) {
        if (strippedTwinUav && listType != D3D12_COMMAND_LIST_TYPE_COPY && !isBeginSplitFlag) {
            return TransitionBarrierAction::ConvertToGlobalUav;
        }
        if ((sanAfter & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 &&
            listType != D3D12_COMMAND_LIST_TYPE_COPY &&
            !isBeginSplitFlag &&
            allowsUav) {
            return TransitionBarrierAction::ConvertToTargetedUav;
        }
        return TransitionBarrierAction::Skip;
    }
    if (strippedTwinUav && listType != D3D12_COMMAND_LIST_TYPE_COPY && !isBeginSplitFlag &&
        outNeedsTwinGlobalUav) {
        *outNeedsTwinGlobalUav = true;
    }
    return TransitionBarrierAction::Forward;
}

void PrepareNativeBarrier(ScarlettCommandList& list, const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    switch (barrier.Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
        RestoreTrackedTexture(list, barrier.Transition.pResource);
        break;
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        if (barrier.UAV.pResource &&
            list.textureStates.Lookup(barrier.UAV.pResource) != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            RestoreTrackedTexture(list, barrier.UAV.pResource);
        }
        break;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
        if (!barrier.Aliasing.pResourceBefore || !barrier.Aliasing.pResourceAfter) {
            // A null alias endpoint can match any resource.
            FlushPendingBarriersIfAny(&list);
            list.RestoreTextureStates();
        } else {
            RestoreTrackedTexture(list, barrier.Aliasing.pResourceBefore);
            RestoreTrackedTexture(list, barrier.Aliasing.pResourceAfter);
        }
        break;
    default:
        break;
    }
}

struct BarrierTelemetryCounters {
    std::atomic<UINT64> bxCalls{0ull};
    std::atomic<UINT64> bxGlobalItems{0ull};
    std::atomic<UINT64> bxTexItems{0ull};
    std::atomic<UINT64> bxBufItems{0ull};
    std::atomic<UINT64> bxGlobalUav{0ull};
    std::atomic<UINT64> bxTargetedUav{0ull};
    std::atomic<UINT64> bxSyncNoneSynced{0ull};
    std::atomic<UINT64> bxDropRtDsTex{0ull};
    std::atomic<UINT64> bxGlobFromGlobal{0ull};
    std::atomic<UINT64> bxGlobFromUnmatBuf{0ull};
    std::atomic<UINT64> bxGlobFromNonUavTex{0ull};
    std::atomic<UINT64> bxGlobFromNonUavBuf{0ull};
    std::atomic<UINT64> bxAliasedPool{0ull};
    std::atomic<UINT64> bxLegacyLayouts{0ull};
    std::atomic<UINT64> rbCalls{0ull};
    std::atomic<UINT64> rbGlobalUav{0ull};
    std::atomic<UINT64> rbTargetedUav{0ull};
};

BarrierTelemetryCounters g_barrierCounters{};

__declspec(noinline) void ResourceBarrierSlowPath(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    UINT numBarriers,
    const D3D12_RESOURCE_BARRIER* barriers,
    void* caller) noexcept
{
    const size_t beforeRetained = self->CheckpointTransferResources();
    const auto rollback = [&](HRESULT hr) noexcept {
        RollbackTransferResources(*self, beforeRetained);
        if (side) {
            side->ClearPerResetCaches();
        }
        self->RecordFailure("ResourceBarrierX", 0xD0, caller, hr, numBarriers);
    };

    constexpr size_t kStackBarrierCap = 32u;
    D3D12_RESOURCE_BARRIER stackTranslated[kStackBarrierCap];
    std::vector<D3D12_RESOURCE_BARRIER> heapTranslated;
    D3D12_RESOURCE_BARRIER* outBuf = stackTranslated;
    const size_t maxOutBarriers = static_cast<size_t>(numBarriers) + 1u;
    if (maxOutBarriers > kStackBarrierCap) {
        try {
            heapTranslated.resize(maxOutBarriers);
        } catch (const std::bad_alloc&) {
            rollback(E_OUTOFMEMORY);
            return;
        }
        outBuf = heapTranslated.data();
    }

    ID3D12Device* expectedDevice = self->cachedDesktopDevice.Get();
    const bool trustRecentRetainedDevice = (expectedDevice != nullptr);
    ComPtr<ID3D12Device> fetchedListDevice;
    ComPtr<IUnknown> expectedDeviceIdentity;
    const D3D12_COMMAND_LIST_TYPE listType =
        side ? GetCachedListTypeFromSide(self, *side) : GetCachedListType(self);
    size_t outCount = 0u;
    bool addedGlobalUavForCommonInvariant = false;
    bool hasTitleGlobalUav = false;
    std::array<ID3D12Resource*, kStackBarrierCap> convertedGlobalResources{};
    size_t convertedGlobalCount = 0u;
    bool convertedGlobalOverflow = false;

    for (UINT i = 0u; i < numBarriers; ++i) {
        D3D12_RESOURCE_BARRIER barrier = barriers[i];
        const size_t beforeItem = self->CheckpointTransferResources();
        HRESULT hr = E_INVALIDARG;
        BarrierTranslateStatus status = BarrierTranslateStatus::Error;
        switch (barrier.Type) {
        case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
            status = TranslateBarrierResourceFast(
                self, side, barrier.Transition.pResource, false,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
            status = TranslateBarrierResourceFast(
                self, side, barrier.Aliasing.pResourceBefore, true,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            if (status == BarrierTranslateStatus::Keep) {
                status = TranslateBarrierResourceFast(
                    self, side, barrier.Aliasing.pResourceAfter, true,
                    expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                    trustRecentRetainedDevice, hr);
            }
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_UAV:
            if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                continue;
            }
            status = TranslateBarrierResourceFast(
                self, side, barrier.UAV.pResource, true,
                expectedDevice, fetchedListDevice, expectedDeviceIdentity,
                trustRecentRetainedDevice, hr);
            break;
        default:
            hr = E_INVALIDARG;
            status = BarrierTranslateStatus::Error;
            break;
        }
        if (status == BarrierTranslateStatus::Error) {
            rollback(hr);
            return;
        }
        if (status == BarrierTranslateStatus::SkipLazy) {
            if (side && self->CheckpointTransferResources() > beforeItem) {
                // The skipped item may have retained and cached one endpoint.
                // Invalidate the raw resource metadata before releasing it.
                side->ClearPerResetCaches();
            }
            RollbackTransferResources(*self, beforeItem);
            continue;
        }
        InvalidateAliasSourceForBarrier(barrier);
        NoteMappedTextureReadbackBarrierWrite(self, barrier);
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            bool needsTwinGlobalUav = false;
            const TransitionBarrierAction action =
                ClassifyAndSanitizeTransitionBarrier(
                    side, barrier.Transition.pResource, listType, barrier, &needsTwinGlobalUav);
            if (action == TransitionBarrierAction::Skip) {
                continue;
            }
            if (action == TransitionBarrierAction::ConvertToTargetedUav) {
                if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    D3D12_RESOURCE_BARRIER uavBarrier{};
                    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    uavBarrier.UAV.pResource = barrier.Transition.pResource;
                    outBuf[outCount++] = uavBarrier;
                }
                cmdlist_telemetry::IncBarriers();
                continue;
            }
            if (action == TransitionBarrierAction::ConvertToGlobalUav) {
                if (convertedGlobalCount < convertedGlobalResources.size()) {
                    convertedGlobalResources[convertedGlobalCount++] = barrier.Transition.pResource;
                } else {
                    convertedGlobalOverflow = true;
                }
                if (!addedGlobalUavForCommonInvariant &&
                    listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    D3D12_RESOURCE_BARRIER uavBarrier{};
                    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    uavBarrier.UAV.pResource = nullptr;
                    outBuf[outCount++] = uavBarrier;
                    addedGlobalUavForCommonInvariant = true;
                    pc_compat::gpu_pass_profiler::NoteScope(
                        self->gpuPassProfileLease.Get(), self->desktop.Get(),
                        pc_compat::gpu_pass_profiler::PassKind::GlobalBarrier);
                }
                cmdlist_telemetry::IncBarriers();
                continue;
            }
            if (action == TransitionBarrierAction::Forward) {
                self->hasUnrestoredDefaultWrite = true;
                if (needsTwinGlobalUav && !addedGlobalUavForCommonInvariant &&
                    listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                    D3D12_RESOURCE_BARRIER uavBarrier{};
                    uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    uavBarrier.UAV.pResource = nullptr;
                    outBuf[outCount++] = uavBarrier;
                    addedGlobalUavForCommonInvariant = true;
                }
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (barrier.UAV.pResource != nullptr &&
                IsUploadOrReadbackHeapResource(barrier.UAV.pResource, side)) {
                continue;
            }
            if (barrier.UAV.pResource == nullptr) {
                hasTitleGlobalUav = true;
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        }
        outBuf[outCount++] = barrier;
    }
    if (outCount > 1u) {
        size_t coalesced = 0u;
        if (IsPhaseProfileEnabledFast()) {
            const size_t inputCount = outCount;
            size_t comparisons = 0u;
            const UINT64 t0 = QueryPerfNow();
            outCount = barrier_contract::CoalesceNativeBarrierBatch(
                outBuf, outCount, &coalesced, &comparisons);
            const UINT64 t1 = QueryPerfNow();
            RecordBarrierCoalesceHistogramSample(
                g_barrierCoalesceProfRb,
                inputCount, outCount, coalesced, comparisons, (t1 > t0) ? (t1 - t0) : 0ull);
        } else {
            outCount = barrier_contract::CoalesceNativeBarrierBatch(outBuf, outCount, &coalesced);
        }
        if (coalesced != 0u) {
            g_barrierNormAtomics.coalescedBarriers.fetch_add(coalesced, std::memory_order_relaxed);
        }
    }
    if (outCount == 0u) {
        return;
    }
    UINT64 rbGlob = 0ull;
    UINT64 rbTgt = 0ull;
    for (size_t i = 0u; i < outCount; ++i) {
        if (outBuf[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (outBuf[i].UAV.pResource == nullptr) ++rbGlob;
            else ++rbTgt;
        }
    }
    g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
    if (rbGlob) g_barrierCounters.rbGlobalUav.fetch_add(rbGlob, std::memory_order_relaxed);
    if (rbTgt) g_barrierCounters.rbTargetedUav.fetch_add(rbTgt, std::memory_order_relaxed);
    if (convertedGlobalOverflow) {
        self->NotifyIndirectClampBarrierOrWrite(nullptr);
    } else {
        for (size_t i = 0u; i < convertedGlobalCount; ++i) {
            self->NotifyIndirectClampBarrierOrWrite(convertedGlobalResources[i]);
        }
    }
    auto shouldNotifyIndirect = [hasTitleGlobalUav](const D3D12_RESOURCE_BARRIER& b) noexcept -> bool {
        return b.Type != D3D12_RESOURCE_BARRIER_TYPE_UAV ||
               b.UAV.pResource != nullptr ||
               hasTitleGlobalUav;
    };
    if (side) {
        for (size_t i = 0u; i < outCount; ++i) {
            PrepareNativeBarrier(*self, outBuf[i]);
            if (outBuf[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                cmdlist_barrier_state::NoteStatefulResourceTransition(
                    *self,
                    outBuf[i].Transition.pResource,
                    outBuf[i].Transition.Subresource,
                    outBuf[i].Transition.StateAfter,
                    outBuf[i].Flags);
            }
            EnqueueNativeBarrier(self, *side, outBuf[i], shouldNotifyIndirect(outBuf[i]));
        }
    } else {
        // The side-state allocation failed. Flush at each boundary so a
        // direct restore never overtakes an earlier translated barrier.
        for (size_t i = 0u; i < outCount; ++i) {
            const auto& b = outBuf[i];
            PrepareNativeBarrier(*self, b);
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                cmdlist_barrier_state::NoteStatefulResourceTransition(
                    *self,
                    b.Transition.pResource,
                    b.Transition.Subresource,
                    b.Transition.StateAfter,
                    b.Flags);
            }
            if (shouldNotifyIndirect(b)) {
                if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                    self->NotifyIndirectClampBarrierOrWrite(b.Transition.pResource);
                } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                    self->NotifyIndirectClampBarrierOrWrite(b.UAV.pResource);
                } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                    self->NotifyIndirectClampBarrierOrWrite(nullptr);
                }
            }
            self->desktop->ResourceBarrier(1u, &b);
            if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                if (auto* const scratch = self->indirectClampScratch.get()) {
                    if (b.UAV.pResource == nullptr) {
                        scratch->NoteGlobalUavBarrierEmittedForGeneration(
                            self->recordingGeneration, self->indirectClampBarrierEpoch);
                    } else if (scratch->RecordingGeneration() == self->recordingGeneration) {
                        scratch->NoteResourceUavBarrierEmitted(b.UAV.pResource);
                    }
                }
            }
        }
    }
}

HRESULT RetainClearResourceFast(
    pc_compat::ScarlettClearResources& retained,
    CommandListCoreSideState* side,
    ID3D12Resource* resource) noexcept
{
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->retainedInClear) {
        return S_OK;
    }
    for (auto it = retained.rbegin(); it != retained.rend(); ++it) {
        if (it->Get() == resource) {
            if (meta) {
                meta->retainedInClear = true;
            }
            if (side) {
                side->dirtyFlags |= kDirtyClearRes;
            }
            return S_OK;
        }
    }
    try {
        retained.emplace_back(resource);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    if (meta) {
        meta->retainedInClear = true;
    }
    if (side) {
        side->dirtyFlags |= kDirtyClearRes;
    }
    return S_OK;
}

HRESULT TryRecordNativeFrameValue(ScarlettCommandList& list, UINT64 address, UINT64 value, bool isDword,
                                 DeferredValueReason* outDeferredReason = nullptr)
{
    const auto noteReason = [&](DeferredValueReason reason) noexcept {
        if (outDeferredReason) *outDeferredReason = reason;
    };
    const UINT64 bytes = isDword ? sizeof(UINT32) : sizeof(UINT64);
    const auto type = GetCachedListType(&list);
    if (!list.poolView || !scarlett_recording::detail::IsDirectOrCompute(type)) {
        noteReason(DeferredValueReason::UnsupportedList);
        return S_FALSE;
    }
    for (const auto& write : list.deferredCompletionWrites) {
        const UINT64 olderBytes = write.isDword ? sizeof(UINT32) : sizeof(UINT64);
        if (write.address < address + bytes && address < write.address + olderBytes) {
            // The earlier value lands after GPU execution on this segment.
            // Keep overlapping later writes in the same ordered publisher.
            noteReason(DeferredValueReason::SameListDeferredOverlap);
            return S_FALSE;
        }
    }

    if (list.resourceRegistry) {
        std::array<UINT64, 2u> window{address, address + bytes};
        const HRESULT overlap = list.resourceRegistry->WithBufferAliasReadView(
            [](const auto& view, void* context) noexcept -> HRESULT {
                const auto& range = *static_cast<const std::array<UINT64, 2u>*>(context);
                return view.HasResourceOverlap(range[0], range[1]) ? S_FALSE : S_OK;
            }, &window);
        // A separate native mirror may own these bytes, including a resource
        // that is registered but has yet to materialize its native backing.
        if (overlap != S_OK) {
            noteReason(DeferredValueReason::ResourceOverlap);
            return overlap;
        }
    }
    if (list.translatedPageDirectory && list.translatedPageDirectory->HasRawArenaOverlap(address, bytes)) {
        noteReason(DeferredValueReason::ArenaOverlap);
        return S_FALSE;
    }

    ComPtr<ID3D12Device> device;
    ID3D12Device* nativeDevice = list.cachedDesktopDevice.Get();
    if (!nativeDevice) {
        const HRESULT hr = list.desktop->GetDevice(IID_PPV_ARGS(&device));
        if (FAILED(hr)) return hr;
        nativeDevice = device.Get();
    }
    constexpr UINT64 pageBytes = ScarlettFrameValueWriter::kPageBytes;
    const UINT64 page = address & ~(pageBytes - 1ull);
    auto* destination = list.frameWrites.FindDestination(page);
    if (!destination) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) ||
            region.Type != MEM_PRIVATE || !scarlett_inplace_detail::IsPageWritable(region.Protect)) {
            noteReason(DeferredValueReason::PageTypeOrProtection);
            return S_FALSE;
        }

        // The title keeps its private marker allocation alive through use and
        // replay. Import just the containing native page, even inside a large
        // Win32 allocation. Remappable views need a separate physical lease.
        constexpr D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, pageBytes, 1u, 1u, 1u,
            DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        ScarlettZeroCopyBufferBinding binding;
        const HRESULT hr = TryOpenScarlettInPlaceBuffer(*nativeDevice, reinterpret_cast<const void*>(page),
            desc, &binding, nullptr, false, {}, L"Scarlett frame marker");
        if (FAILED(hr)) {
            if (hr == E_OUTOFMEMORY || queue_state_detail::IsDeviceRemovedHResult(hr)) return hr;
            noteReason(DeferredValueReason::PageOpenFailed);
            return S_FALSE;
        }
        destination = binding.Resource();
        if (!list.RetainTransferResource(destination)) return E_OUTOFMEMORY;
        list.frameWrites.RememberDestination(page, destination);
    }
    FlushPendingBarriersIfAny(&list);
    if (FAILED(list.recordingStatus)) return list.recordingStatus;
    return list.frameWrites.Record(*nativeDevice, *list.desktop.Get(), *destination, address - page,
        value, isDword, list.frameMarkerUploads);
}

HRESULT RecordFrameValue(ScarlettCommandList& list, UINT_PTR address, UINT64 value, bool isDword,
                         UINT64& resolved, bool& deferred)
{
    const UINT64 bytes = isDword ? sizeof(UINT32) : sizeof(UINT64);
    resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    if (!resolved || resolved % bytes != 0ull) return E_INVALIDARG;
    bool needsCpuPublication = false;
    if (!FastQueryWritableCompletionQword(resolved & ~7ull, &needsCpuPublication)) return E_INVALIDARG;

    auto* side = GetOrCreateSideState(&list);
    if (!side) return E_OUTOFMEMORY;
    try {
        side->recordedValueWrites.push_back({resolved, value, !isDword, false});
        // Tracked XMem views need a physical write lease; guarded pages
        // need the existing publisher to disarm and notify CPU observers.
        DeferredValueReason deferredReason = needsCpuPublication
            ? DeferredValueReason::XmemOrProtected : DeferredValueReason::None;
        const HRESULT native = needsCpuPublication
            ? S_FALSE : TryRecordNativeFrameValue(list, resolved, value, isDword, &deferredReason);
        if (FAILED(native)) {
            side->recordedValueWrites.pop_back();
            return native;
        }
        if (native == S_FALSE) {
            try {
                list.deferredCompletionWrites.emplace_back(resolved, value, isDword);
            } catch (...) {
                side->recordedValueWrites.pop_back();
                throw;
            }
            side->recordedValueWrites.back().needsDeferredPublish = true;
            side->recordedValueWrites.back().deferredReason = deferredReason;
            cmdlist_telemetry::IncDeferredFrameValue(static_cast<std::uint8_t>(deferredReason));
            deferred = true;
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    MarkListDirty(&list, kDirtyFrameWrites);
    return S_OK;
}

HRESULT RecordValueWait(ScarlettCommandList* self, UINT_PTR address, UINT comparison,
                        UINT64 reference, UINT64 mask, UINT flags, bool is64Bit) noexcept
{
    // GDKX WAIT_FLAGS selects an engine; desktop queue ordering is conservative.
    if (comparison < D3D12_COMPARISON_FUNC_NEVER || comparison > D3D12_COMPARISON_FUNC_ALWAYS)
        return E_INVALIDARG;
    if ((flags & ~3u) != 0u) return E_NOTIMPL;
    const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    if (!resolved || resolved % (is64Bit ? sizeof(UINT64) : sizeof(UINT32)) != 0)
        return E_INVALIDARG;
    if (comparison == D3D12_COMPARISON_FUNC_ALWAYS) return S_OK;
    auto* side = GetOrCreateSideState(self);
    if (!side) return E_OUTOFMEMORY;
    // Address waits gate a host segment. Seal an observable Xbox prefix before
    // appending this wait so queue scheduling never gates an earlier copy,
    // draw or dispatch on a condition that originally followed it.
    const bool needsPrefix = !side->recordedValueWrites.empty() ||
        (side->dirtyFlags & kDirtyNativeSegmentWork) != 0u || side->pendingBarrierCount != 0u ||
        self->textureStates.HasTrackedResources();
    // A caller who took the native list may have untracked work. Do not
    // move the wait to the start, or restore only a subset of its state.
    if (self->externalNativeUsedInRecording ||
        (needsPrefix && UsesNativeOnlyStandardRecording(self))) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (side->openNativeQueries != 0u) return DXGI_ERROR_INVALID_CALL;
    if (self->desktop && needsPrefix) {
        const HRESULT hr = SealValuePrefix(self, *side);
        if (FAILED(hr)) return hr;
    }
    try {
        side->recordedValueWaits.push_back({resolved, reference, mask, comparison, flags, is64Bit});
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

constexpr UINT kStackClearRects = 64u;

HRESULT CopyAndValidateClearRects(
    UINT rectCount,
    const D3D12_RECT* rects,
    std::array<D3D12_RECT, kStackClearRects>& stackRects,
    std::vector<D3D12_RECT>& heapRects,
    const D3D12_RECT*& outRectPtr) noexcept
{
    outRectPtr = nullptr;
    if (rectCount == 0u) {
        return S_OK;
    }
    if (!rects) {
        return E_INVALIDARG;
    }
    D3D12_RECT* dst = nullptr;
    if (rectCount <= kStackClearRects) {
        dst = stackRects.data();
    } else {
        try {
            heapRects.resize(rectCount);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        dst = heapRects.data();
    }
    if (!FastSehCopyCurrentProcessMemory(
            dst, rects, static_cast<SIZE_T>(rectCount) * sizeof(D3D12_RECT))) {
        return E_INVALIDARG;
    }
    for (UINT i = 0u; i < rectCount; ++i) {
        if (dst[i].left > dst[i].right || dst[i].top > dst[i].bottom) {
            return E_INVALIDARG;
        }
    }
    outRectPtr = dst;
    return S_OK;
}

HRESULT RecordLegacyTextureLayoutBarrier(
    ScarlettCommandList* self, CommandListCoreSideState& side, const D3D12_TEXTURE_BARRIER& barrier,
    ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
    D3D12_RESOURCE_BARRIER_FLAGS flags) noexcept
{
    const auto& range = barrier.Subresources;
    const auto emit = [&](UINT index) {
        D3D12_RESOURCE_BARRIER transition{};
        transition.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        transition.Flags = flags;
        transition.Transition = {resource, index, before, after};
        cmdlist_barrier_state::NoteStatefulResourceTransition(
            *self, resource, index, after, flags);
        EnqueueNativeBarrier(self, side, transition);
    };
    if (range.NumMipLevels == 0u &&
        range.IndexOrFirstMipLevel == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
        emit(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        return S_OK;
    }

    const auto desc = resource->GetDesc();
    const UINT mips = desc.MipLevels;
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
    D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{desc.Format, 0u};
    ComPtr<ID3D12Device> resourceDevice;
    ID3D12Device* device = self->cachedDesktopDevice.Get();
    if (!device && SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf())))) {
        device = resourceDevice.Get();
    }
    if (!device || FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo))) ||
        mips == 0u || slices == 0u || formatInfo.PlaneCount == 0u) {
        return E_INVALIDARG;
    }
    const UINT planes = formatInfo.PlaneCount;
    if (range.NumMipLevels == 0u) {
        if (range.IndexOrFirstMipLevel >= mips * slices * planes) {
            return E_INVALIDARG;
        }
        emit(range.IndexOrFirstMipLevel);
        return S_OK;
    }
    if (range.IndexOrFirstMipLevel >= mips || range.NumMipLevels > mips - range.IndexOrFirstMipLevel ||
        range.FirstArraySlice >= slices || range.NumArraySlices == 0u ||
        range.NumArraySlices > slices - range.FirstArraySlice ||
        range.FirstPlane >= planes || range.NumPlanes == 0u || range.NumPlanes > planes - range.FirstPlane) {
        return E_INVALIDARG;
    }
    if (range.NumMipLevels == mips && range.NumArraySlices == slices && range.NumPlanes == planes) {
        emit(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
        return S_OK;
    }
    for (UINT plane = range.FirstPlane; plane < range.FirstPlane + range.NumPlanes; ++plane) {
        for (UINT slice = range.FirstArraySlice; slice < range.FirstArraySlice + range.NumArraySlices; ++slice) {
            for (UINT mip = range.IndexOrFirstMipLevel; mip < range.IndexOrFirstMipLevel + range.NumMipLevels; ++mip) {
                emit(mip + slice * mips + plane * mips * slices);
            }
        }
    }
    return S_OK;
}

D3D12_RESOURCE_STATES ResolveAliasedDiscardState(
    const D3D12_RESOURCE_DESC& desc,
    D3D12_COMMAND_LIST_TYPE listType,
    D3D12_BARRIER_LAYOUT layoutAfter) noexcept
{
    static_cast<void>(layoutAfter);
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        listType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return D3D12_RESOURCE_STATE_COMMON;
    }
    // Per D3D12 placed-resource aliasing rules, only RT/DS textures require
    // DiscardResource metadata initialization after an ALIASING barrier.
    // Non-RT/DS compute/UAV/exposure/GI textures emit ALIASING only.
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        return D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) {
        return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    }
    return D3D12_RESOURCE_STATE_COMMON;
}

void RecordAliasedPoolActivationBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    D3D12_COMMAND_LIST_TYPE listType,
    ID3D12Resource* unwrapped,
    D3D12_BARRIER_LAYOUT layoutAfter,
    const D3D12_TEXTURE_BARRIER& tb,
    bool hasCommonRestTag) noexcept
{
    D3D12_RESOURCE_BARRIER aliasBarrier{};
    aliasBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    aliasBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    aliasBarrier.Aliasing.pResourceBefore = nullptr;
    aliasBarrier.Aliasing.pResourceAfter = unwrapped;
    PrepareNativeBarrier(*self, aliasBarrier);
    // Texture activation path (buffer activations use RecordAliasedPoolBufferActivationBarrier).
    EnqueueNativeBarrier(self, side, aliasBarrier, /*notifyIndirectClamp=*/false);

    if (!hasCommonRestTag || !self->desktop) {
        return;
    }

    D3D12_RESOURCE_DESC desc{};
    if (auto* const cached = side.FindVerifiedResource(unwrapped); cached && cached->hasDesc) {
        desc = cached->desc;
    } else {
        desc = unwrapped->GetDesc();
        side.RecordVerifiedResource(unwrapped, &desc);
    }
    const D3D12_RESOURCE_STATES discardState =
        ResolveAliasedDiscardState(desc, listType, layoutAfter);
    if (discardState == D3D12_RESOURCE_STATE_COMMON) {
        return;
    }

    const auto& range = tb.Subresources;
    bool discardWhole =
        (range.NumMipLevels == 0u &&
         range.IndexOrFirstMipLevel == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
    UINT mips = 0u;
    UINT slices = 0u;
    UINT planes = 1u;
    bool subrangeValid = false;
    if (!discardWhole) {
        mips = desc.MipLevels;
        slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
            ? 1u
            : static_cast<UINT>(desc.DepthOrArraySize);
        D3D12_FEATURE_DATA_FORMAT_INFO formatInfo{desc.Format, 0u};
        ComPtr<ID3D12Device> resourceDevice;
        ID3D12Device* device = self->cachedDesktopDevice.Get();
        if (!device && SUCCEEDED(unwrapped->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf())))) {
            device = resourceDevice.Get();
        }
        if (device &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &formatInfo, sizeof(formatInfo))) &&
            mips > 0u && slices > 0u && formatInfo.PlaneCount > 0u) {
            planes = formatInfo.PlaneCount;
            if (range.NumMipLevels == 0u) {
                subrangeValid = (range.IndexOrFirstMipLevel < mips * slices * planes);
            } else if (range.IndexOrFirstMipLevel < mips &&
                       range.NumMipLevels <= mips - range.IndexOrFirstMipLevel &&
                       range.FirstArraySlice < slices &&
                       range.NumArraySlices > 0u &&
                       range.NumArraySlices <= slices - range.FirstArraySlice &&
                       range.FirstPlane < planes &&
                       range.NumPlanes > 0u &&
                       range.NumPlanes <= planes - range.FirstPlane) {
                if (range.IndexOrFirstMipLevel == 0u && range.NumMipLevels == mips &&
                    range.FirstArraySlice == 0u && range.NumArraySlices == slices &&
                    range.FirstPlane == 0u && range.NumPlanes == planes) {
                    discardWhole = true;
                } else {
                    subrangeValid = true;
                }
            }
        }
        if (!discardWhole && !subrangeValid) {
            return;
        }
    }

    D3D12_RESOURCE_BARRIER toDiscard{};
    toDiscard.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDiscard.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    toDiscard.Transition = {
        unwrapped,
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON,
        discardState,
    };
    EnqueueNativeBarrier(self, side, toDiscard, /*notifyIndirectClamp=*/false);
    FlushPendingBarriersIfAny(self);

    // DiscardResource is unpredicated. Rebinding would resample the title's predicate buffer.
    if (discardWhole) {
        self->desktop->DiscardResource(unwrapped, nullptr);
    } else if (range.NumMipLevels == 0u) {
        const D3D12_DISCARD_REGION reg{0u, nullptr, range.IndexOrFirstMipLevel, 1u};
        self->desktop->DiscardResource(unwrapped, &reg);
    } else {
        for (UINT plane = range.FirstPlane; plane < range.FirstPlane + range.NumPlanes; ++plane) {
            for (UINT slice = range.FirstArraySlice; slice < range.FirstArraySlice + range.NumArraySlices; ++slice) {
                const UINT firstSub = range.IndexOrFirstMipLevel + slice * mips + plane * mips * slices;
                const D3D12_DISCARD_REGION reg{0u, nullptr, firstSub, range.NumMipLevels};
                self->desktop->DiscardResource(unwrapped, &reg);
            }
        }
    }
    D3D12_RESOURCE_BARRIER toCommon = toDiscard;
    std::swap(toCommon.Transition.StateBefore, toCommon.Transition.StateAfter);
    EnqueueNativeBarrier(self, side, toCommon, /*notifyIndirectClamp=*/false);
}

void RecordAliasedPoolBufferActivationBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    ID3D12Resource* unwrapped) noexcept
{
    D3D12_RESOURCE_BARRIER aliasBarrier{};
    aliasBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    aliasBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    aliasBarrier.Aliasing.pResourceBefore = nullptr;
    aliasBarrier.Aliasing.pResourceAfter = unwrapped;
    PrepareNativeBarrier(*self, aliasBarrier);
    // Buffers require no DiscardResource on aliasing activation, but may be
    // consumed as indirect-argument buffers so notify indirect-clamp tracking.
    EnqueueNativeBarrier(self, side, aliasBarrier, /*notifyIndirectClamp=*/true);
}

__declspec(noinline) bool TrySehQueryInterfaceQueryHeap(
    void* candidate, ID3D12QueryHeap** outHeap) noexcept
{
    if (!candidate || !outHeap) {
        return false;
    }
    *outHeap = nullptr;
    __try {
        void* const vtbl = *reinterpret_cast<void* const*>(candidate);
        if (!vtbl) {
            return false;
        }
        volatile FARPROC qiSlot = *reinterpret_cast<const FARPROC*>(vtbl);
        if (!qiSlot) {
            return false;
        }
        ID3D12QueryHeap* resolved = nullptr;
        const HRESULT hr = static_cast<IUnknown*>(candidate)->QueryInterface(
            __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&resolved));
        if (SUCCEEDED(hr) && resolved) {
            *outHeap = resolved;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outHeap = nullptr;
        return false;
    }
}

bool TryAcquireNativeQueryHeap(
    ScarlettCommandList* self, void* rawHeap, ComPtr<ID3D12QueryHeap>& outHeap) noexcept
{
    outHeap.Reset();
    if (!self || !self->desktop || !rawHeap) {
        return false;
    }
    ID3D12QueryHeap* rawResolved = nullptr;
    if (!TrySehQueryInterfaceQueryHeap(rawHeap, &rawResolved) || !rawResolved) {
        return false;
    }
    outHeap.Attach(rawResolved);
    ComPtr<ID3D12Device> heapDev;
    if (FAILED(outHeap->GetDevice(IID_PPV_ARGS(heapDev.GetAddressOf()))) || !heapDev) {
        outHeap.Reset();
        return false;
    }
    ID3D12Device* expectedDev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> listDev;
    if (!expectedDev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(listDev.GetAddressOf())))) {
        expectedDev = listDev.Get();
    }
    if (expectedDev && heapDev.Get() != expectedDev) {
        ComPtr<IUnknown> heapId;
        ComPtr<IUnknown> expectedId;
        if (FAILED(heapDev.As(&heapId)) || FAILED(expectedDev->QueryInterface(IID_PPV_ARGS(expectedId.GetAddressOf()))) ||
            heapId.Get() != expectedId.Get()) {
            outHeap.Reset();
            return false;
        }
    }
    return true;
}

// Query count and translated heap type recorded by CreateQueryHeapSafe on
// the native heap object itself; keep both GUIDs in sync with
// d3d12_xs_device.cpp. Heaps not created through ScarlettDevice carry no
// record and keep the unclamped path.
bool TryGetRecordedQueryHeapCount(ID3D12QueryHeap* heap, UINT& outCount) noexcept
{
    outCount = 0u;
    if (!heap) {
        return false;
    }
    constexpr GUID kQueryHeapCountGuid{
        0x7b3f9a21, 0x4d8e, 0x4c6a, {0xa5, 0x38, 0x91, 0xe2, 0x66, 0x0d, 0xf7, 0x58}};
    UINT size = sizeof(outCount);
    return SUCCEEDED(heap->GetPrivateData(kQueryHeapCountGuid, &size, &outCount)) &&
        size == sizeof(outCount);
}

bool TryGetRecordedQueryHeapType(ID3D12QueryHeap* heap, D3D12_QUERY_HEAP_TYPE& outType) noexcept
{
    outType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    if (!heap) {
        return false;
    }
    constexpr GUID kQueryHeapTypeGuid{
        0x7b3f9a22, 0x4d8e, 0x4c6a, {0xa5, 0x38, 0x91, 0xe2, 0x66, 0x0d, 0xf7, 0x59}};
    UINT size = sizeof(outType);
    return SUCCEEDED(heap->GetPrivateData(kQueryHeapTypeGuid, &size, &outType)) &&
        size == sizeof(outType);
}

// NEW-Q2-3: one title query heap normally passes through Begin, End and
// Resolve on the recording thread, repeating the QueryInterface, device
// fetch and recorded count/type reads each time. A single-entry thread-local
// cache serves the repeated acquisition when it is provably the same
// object: it is only populated when the caller's raw heap pointer is the
// resolved native heap itself, and the entry holds strong references to
// that heap and its device. While those references live the object cannot
// be destroyed, so its address cannot be reused by a newly created heap;
// a pointer-only cache without the strong references would be exposed to
// exactly that same-address-new ABA case. Proxy heaps whose raw pointer
// differs from the resolved native heap are never cached and always take
// the full acquisition path. The recorded count and heap type are
// immutable private data set at creation, so caching them with the heap
// is sound.
struct QueryHeapAcquireCacheEntry {
    ComPtr<ID3D12QueryHeap> resolved;
    ComPtr<ID3D12Device> heapDevice;
    UINT count = 0u;
    bool hasCount = false;
    D3D12_QUERY_HEAP_TYPE heapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    bool hasType = false;
};

thread_local QueryHeapAcquireCacheEntry g_queryHeapAcquireCache{};

bool TryAcquireQueryHeapCached(
    ScarlettCommandList* self, void* rawHeap, ComPtr<ID3D12QueryHeap>& outHeap,
    bool& outHasCount, UINT& outCount, bool& outHasType, D3D12_QUERY_HEAP_TYPE& outHeapType) noexcept
{
    outHeap.Reset();
    outHasCount = false;
    outCount = 0u;
    outHasType = false;
    outHeapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    if (!self || !rawHeap) {
        return false;
    }
    auto& cache = g_queryHeapAcquireCache;
    if (cache.resolved && cache.resolved.Get() == static_cast<ID3D12QueryHeap*>(rawHeap)) {
        ID3D12Device* const expectedDev = self->cachedDesktopDevice.Get();
        if (expectedDev && cache.heapDevice.Get() == expectedDev) {
            outHeap = cache.resolved;
            outHasCount = cache.hasCount;
            outCount = cache.count;
            outHasType = cache.hasType;
            outHeapType = cache.heapType;
            return true;
        }
        // Different or not-yet-known list device: fall through to the full
        // acquisition, which performs the identity comparison itself.
    }
    if (!TryAcquireNativeQueryHeap(self, rawHeap, outHeap)) {
        return false;
    }
    outHasCount = TryGetRecordedQueryHeapCount(outHeap.Get(), outCount);
    outHasType = TryGetRecordedQueryHeapType(outHeap.Get(), outHeapType);
    if (outHeap.Get() == static_cast<ID3D12QueryHeap*>(rawHeap)) {
        ComPtr<ID3D12Device> heapDevice;
        if (SUCCEEDED(outHeap->GetDevice(IID_PPV_ARGS(heapDevice.GetAddressOf()))) && heapDevice) {
            cache.resolved = outHeap;
            cache.heapDevice = std::move(heapDevice);
            cache.count = outCount;
            cache.hasCount = outHasCount;
            cache.heapType = outHeapType;
            cache.hasType = outHasType;
        }
    }
    return true;
}

// Official GDKX 261000 & Desktop D3D12 both use D3D12_QUERY_TYPE_TIMESTAMP (2)
// for direct, compute, and copy/DMA timestamp queries (value 8 is Desktop
// D3D12_QUERY_TYPE_VIDEO_DECODE_STATISTICS, not a copy-queue timestamp enum).
UINT64 QueryTypeResultStrideBytes(D3D12_QUERY_TYPE type) noexcept
{
    switch (type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
    case D3D12_QUERY_TYPE_TIMESTAMP:
        return sizeof(UINT64);
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
        return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS1:
        return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
        return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
    default:
        return 0ull;
    }
}

bool IsQueryTypeAllowedOnList(
    D3D12_QUERY_TYPE type, D3D12_COMMAND_LIST_TYPE listType, bool isBegin) noexcept
{
    if (isBegin && type == D3D12_QUERY_TYPE_TIMESTAMP) {
        return false;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        return type == D3D12_QUERY_TYPE_TIMESTAMP;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        return type == D3D12_QUERY_TYPE_TIMESTAMP ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT || listType == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        return type == D3D12_QUERY_TYPE_OCCLUSION ||
               type == D3D12_QUERY_TYPE_BINARY_OCCLUSION ||
               type == D3D12_QUERY_TYPE_TIMESTAMP ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ||
               type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2 ||
               type == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
    }
    return false;
}

// Desktop D3D12 assigns each query type to one query heap type, with
// three shared cases: occlusion and binary occlusion share the occlusion
// heap, the four stream-output statistics queries share the
// SO-statistics heap, and the timestamp query is valid on both the
// timestamp heap and the copy-queue timestamp heap (the translated DMA
// timestamp heap types land on the latter). Which command lists may
// carry a given query type is decided separately by
// IsQueryTypeAllowedOnList above. Callers only apply this check when a
// heap type was recorded at creation; heaps without a record are not
// judged here.
bool IsQueryTypeCompatibleWithHeapType(
    D3D12_QUERY_TYPE queryType, D3D12_QUERY_HEAP_TYPE heapType) noexcept
{
    switch (heapType) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
        return queryType == D3D12_QUERY_TYPE_OCCLUSION ||
               queryType == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
    case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
        return queryType == D3D12_QUERY_TYPE_TIMESTAMP;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
        return queryType == D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
        return queryType == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
    case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS:
        return queryType == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0 ||
               queryType == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1 ||
               queryType == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2 ||
               queryType == D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3;
    case D3D12_QUERY_HEAP_TYPE_VIDEO_DECODE_STATISTICS:
        return queryType == D3D12_QUERY_TYPE_VIDEO_DECODE_STATISTICS;
    default:
        return false;
    }
}

// C11: returns false when the keep-alive registration could not be
// completed (missing side state or allocation failure). Callers must
// complete this registration, or surface the failure, before recording a
// native query that depends on the heap; a heap already present keeps the
// normal dedup behaviour and reports success.
bool RetainQueryHeapDedup(
    CommandListCoreSideState* side, ID3D12QueryHeap* heap) noexcept
{
    if (!side || !heap) {
        return false;
    }
    for (const auto& existing : side->retainedQueryHeaps) {
        if (existing.Get() == heap) {
            return true;
        }
    }
    try {
        side->retainedQueryHeaps.emplace_back(heap);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool IsFloatClearCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_A8_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return true;
    default:
        return false;
    }
}

bool IsUintClearCompatibleFormat(DXGI_FORMAT fmt, bool isRawBuffer) noexcept
{
    if (isRawBuffer) {
        return fmt == DXGI_FORMAT_R32_TYPELESS || fmt == DXGI_FORMAT_UNKNOWN;
    }
    if (IsFloatClearCompatibleFormat(fmt)) {
        return true;
    }
    return pc_compat::srv_backing::IsIntegerUmaSrvFormat(fmt);
}

bool IsTypelessUavClearCompatibleFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return true;
    default:
        return false;
    }
}

std::atomic<UINT64> g_clearUavUintExecuted{0ull};
std::atomic<UINT64> g_clearUavFloatExecuted{0ull};
std::atomic<UINT64> g_clearUavFloatAsRawUint{0ull};
std::atomic<UINT64> g_clearUavSkipped{0ull};

HRESULT EnsureClearTextureState(
    ScarlettCommandList& list, ID3D12Resource& resource, D3D12_RESOURCE_STATES state,
    std::span<const CommandListTextureStates::AttachmentRange> ranges = {}) noexcept
{
    auto* device = list.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> deviceHold;
    if (!device) {
        const HRESULT hr = list.desktop->GetDevice(IID_PPV_ARGS(deviceHold.GetAddressOf()));
        if (FAILED(hr)) return hr;
        device = deviceHold.Get();
    }
    if (!device) return E_POINTER;
    return ranges.empty()
        ? list.textureStates.Ensure(*list.desktop.Get(), *device, resource,
              D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state)
        : list.textureStates.EnsureAttachments(*list.desktop.Get(), *device, ranges);
}

HRESULT EnsureClearAttachmentState(
    ScarlettCommandList& list, const pc_compat::ScarlettClearView& view,
    const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state,
    std::span<const UINT> planes) noexcept
{
    std::array<CommandListTextureStates::AttachmentRange, 2u> ranges{};
    for (size_t i = 0u; i < planes.size(); ++i) {
        const HRESULT hr = CommandListTextureStates::AttachmentRange::FromView(
            view, desc, planes[i], state, ranges[i]);
        if (FAILED(hr)) return hr;
    }
    return EnsureClearTextureState(list, *view.resource.Get(), state, std::span(ranges).first(planes.size()));
}

size_t GetBufferClearRanges(const D3D12_BUFFER_UAV& buffer, UINT64 elementBytes,
    std::span<const D3D12_RECT> rects, std::span<WritableBufferRange> ranges) noexcept
{
    const UINT64 base = buffer.FirstElement * elementBytes;
    if (rects.empty()) {
        ranges[0] = {base, base + buffer.NumElements * elementBytes};
        return 1u;
    }
    size_t count = 0u;
    for (const auto& rect : rects) {
        const UINT64 left = static_cast<UINT64>((std::max)(0L, rect.left));
        const UINT64 right = (std::min)(UINT64{buffer.NumElements},
            static_cast<UINT64>((std::max)(0L, rect.right)));
        if (left < right) ranges[count++] = {base + left * elementBytes, base + right * elementBytes};
    }
    auto used = ranges.first(count);
    std::sort(used.begin(), used.end(), [](const auto& lhs, const auto& rhs) { return lhs.begin < rhs.begin; });
    size_t merged = 0u;
    for (const auto& range : used) {
        if (merged && range.begin <= ranges[merged - 1u].end) {
            auto& end = ranges[merged - 1u].end;
            end = (std::max)(end, range.end);
        } else {
            ranges[merged++] = range;
        }
    }
    return merged;
}

template <bool IsFloat>
void ClearUnorderedAccessViewImpl(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const std::conditional_t<IsFloat, FLOAT, UINT>* values,
    UINT numRects,
    const D3D12_RECT* pRects,
    const char* opName,
    UINT vtableSlot,
    void* callerAddr) noexcept
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    const auto fail = [&](HRESULT hr) noexcept {
        g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure(opName, vtableSlot, callerAddr, hr, gpuHandle.ptr, cpuHandle.ptr, numRects);
    };
    if (self->closed) {
        fail(DXGI_ERROR_INVALID_CALL);
        return;
    }
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType = side
        ? GetCachedListTypeFromSide(self, *side)
        : GetCachedListType(self);
    if ((listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
        !self->desktop || !self->descriptors) {
        fail(DXGI_ERROR_INVALID_CALL);
        return;
    }
    using ValueT = std::conditional_t<IsFloat, FLOAT, UINT>;
    std::array<ValueT, 4> clearVals{};
    if (!values || !FastSehCopyCurrentProcessMemory(clearVals.data(), values, sizeof(clearVals))) {
        fail(E_INVALIDARG);
        return;
    }
    std::array<D3D12_RECT, kStackClearRects> stackRects{};
    std::vector<D3D12_RECT> heapRects;
    const D3D12_RECT* rectPtr = nullptr;
    const HRESULT rectHr = CopyAndValidateClearRects(numRects, pRects, stackRects, heapRects, rectPtr);
    if (FAILED(rectHr)) {
        fail(rectHr);
        return;
    }

    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    const HRESULT gpuHr = self->descriptors->ResolveGpuTableForTranslated(
        gpuHandle.ptr, 1u, nativeGpu, &visibleHeap, nullptr, &heapType, &lease,
        /*requireFullSpan=*/true, /*requireCbvSnapshot=*/false);
    if (FAILED(gpuHr) || !visibleHeap || nativeGpu.ptr == 0ull ||
        heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        fail(FAILED(gpuHr) ? gpuHr : E_INVALIDARG);
        return;
    }

    using Bridge = pc_compat::ScarlettDescriptorBridge;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    ComPtr<ID3D12Resource> viewResource;
    if (lease) {
        for (const auto& binding : lease->PublishedUavBindings()) {
            if (binding.slot == 0u) {
                view = binding.desc;
                viewResource = binding.resource;
                break;
            }
        }
    }
    if (!viewResource && self->descriptors->InspectStagedGpuUav(gpuHandle.ptr, visibleHeap, view, viewResource) ==
            Bridge::UavMirrorInspection::TypedNull) {
        // An explicitly empty UAV contains no elements to clear.
        return;
    }

    Bridge::UavShadowEntry shadowEntry{};
    const auto selectShadow = [&](std::span<const Bridge::UavShadowEntry> shadows) noexcept {
        for (const auto& entry : shadows) {
            // Clear uses the primary GPU descriptor, never the separate RAW bank.
            if (!entry.rawTwin && entry.shadowResource &&
                (!viewResource || entry.shadowResource.Get() == viewResource.Get())) {
                shadowEntry = entry;
                return;
            }
        }
    };
    if (lease && !lease->UavShadows().empty()) {
        selectShadow(lease->UavShadows());
    } else {
        std::vector<Bridge::UavShadowEntry> shadowScratch;
        (void)self->descriptors->CollectUavShadowsForGpuRange(gpuHandle, 1u, shadowScratch);
        selectShadow(shadowScratch);
    }

    const bool isShadow = shadowEntry.shadowResource != nullptr;
    ID3D12Resource* const unwrappedTitleRes = pResource ? pc_compat::ScarlettResource::Unwrap(pResource) : nullptr;
    ID3D12Resource* const targetRes = isShadow ? shadowEntry.shadowResource.Get() : unwrappedTitleRes;
    if (!unwrappedTitleRes || (!isShadow && viewResource && viewResource.Get() != targetRes)) {
        fail(E_INVALIDARG);
        return;
    }
    if (shadowEntry.readOnly || IsUploadOrReadbackHeapResource(targetRes, side) ||
        !ResourceAllowsUavCached(targetRes, side)) {
        fail(DXGI_ERROR_UNSUPPORTED);
        return;
    }

    const D3D12_RESOURCE_DESC targetDesc = targetRes->GetDesc();
    const bool targetIsBuffer = (targetDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (targetIsBuffer && numRects > 0u) {
        for (UINT i = 0u; i < numRects; ++i) {
            if (rectPtr[i].top != 0 || rectPtr[i].bottom != 1) {
                fail(E_INVALIDARG);
                return;
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    if (isShadow) {
        // In shadow mode nativeGpu describes shadowEntry.shadowResource; nativeCpu must match that exact
        // shadow descriptor from the staging heap rather than cpuHandle (which may reference sourceNativeResource).
        static_cast<void>(self->descriptors->TryResolveGpuToStagingCpu(gpuHandle.ptr, 1u, nativeCpu));
        if (nativeCpu.ptr == 0ull) {
            fail(E_INVALIDARG);
            return;
        }
    } else {
        if (cpuHandle.ptr != 0ull) {
            static_cast<void>(self->descriptors->MaterializeHandle(
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpuHandle.ptr, &nativeCpu));
        }
        if (nativeCpu.ptr == 0ull) {
            D3D12_CPU_DESCRIPTOR_HANDLE gpuStagingCpu{};
            if (self->descriptors->TryResolveGpuToStagingCpu(gpuHandle.ptr, 1u, gpuStagingCpu) &&
                gpuStagingCpu.ptr != 0ull) {
                nativeCpu = gpuStagingCpu;
            }
        }
        if (nativeCpu.ptr == 0ull) {
            fail(E_INVALIDARG);
            return;
        }
    }

    if (targetIsBuffer && view.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        fail(DXGI_ERROR_UNSUPPORTED);
        return;
    }
    const bool isRawBufferUav = targetIsBuffer && (view.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    const bool isStructuredBufferUav = targetIsBuffer && view.Buffer.StructureByteStride != 0u;
    const DXGI_FORMAT effectiveFormat = view.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN
        ? (isShadow ? shadowEntry.shadowViewFormat : targetDesc.Format) : view.Format;

    std::array<WritableBufferRange, kStackClearRects> stackRanges{};
    std::vector<WritableBufferRange> heapRanges;
    std::span<WritableBufferRange> bufferRanges;
    if (targetIsBuffer) {
        const UINT64 elementBytes = isRawBufferUav ? 4ull : isStructuredBufferUav ? view.Buffer.StructureByteStride :
            pc_compat::srv_backing::TypedBufferElementBytes(effectiveFormat);
        const UINT64 capacity = elementBytes ? targetDesc.Width / elementBytes : 0ull;
        if (!elementBytes || view.Buffer.FirstElement > capacity ||
            view.Buffer.NumElements > capacity - view.Buffer.FirstElement) {
            fail(DXGI_ERROR_UNSUPPORTED);
            return;
        }
        if (!view.Buffer.NumElements) return;
        bufferRanges = stackRanges;
        if (numRects > stackRanges.size()) {
            try {
                heapRanges.resize(numRects);
            } catch (const std::bad_alloc&) {
                fail(E_OUTOFMEMORY);
                return;
            }
            bufferRanges = heapRanges;
        }
        bufferRanges = bufferRanges.first(GetBufferClearRanges(view.Buffer, elementBytes,
            std::span<const D3D12_RECT>(rectPtr, numRects), bufferRanges));
        if (bufferRanges.empty()) return;
    }

    bool emitAsRawUintBits = false;
    const bool typelessTexClear =
        !targetIsBuffer && IsTypelessUavClearCompatibleFormat(effectiveFormat);
    if constexpr (IsFloat) {
        if (isRawBufferUav) {
            // Desktop D3D12 rejects ClearUnorderedAccessViewFloat on R32_TYPELESS RAW buffers;
            // emit ClearUnorderedAccessViewUint with the raw IEEE-754 float bit patterns instead.
            emitAsRawUintBits = true;
        } else if (!typelessTexClear && !IsFloatClearCompatibleFormat(effectiveFormat)) {
            fail(DXGI_ERROR_UNSUPPORTED);
            return;
        }
    } else {
        if (!isStructuredBufferUav && !typelessTexClear &&
            !IsUintClearCompatibleFormat(effectiveFormat, isRawBufferUav)) {
            fail(DXGI_ERROR_UNSUPPORTED);
            return;
        }
    }

    auto emitDesktopClear = [&]() noexcept {
        if constexpr (IsFloat) {
            if (emitAsRawUintBits) {
                UINT rawBits[4]{
                    std::bit_cast<UINT>(clearVals[0]),
                    std::bit_cast<UINT>(clearVals[1]),
                    std::bit_cast<UINT>(clearVals[2]),
                    std::bit_cast<UINT>(clearVals[3])};
                self->desktop->ClearUnorderedAccessViewUint(
                    nativeGpu, nativeCpu, targetRes, rawBits, numRects, rectPtr);
                g_clearUavFloatAsRawUint.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                self->desktop->ClearUnorderedAccessViewFloat(
                    nativeGpu, nativeCpu, targetRes, clearVals.data(), numRects, rectPtr);
                g_clearUavFloatExecuted.fetch_add(1ull, std::memory_order_relaxed);
            }
        } else {
            self->desktop->ClearUnorderedAccessViewUint(
                nativeGpu, nativeCpu, targetRes, clearVals.data(), numRects, rectPtr);
            g_clearUavUintExecuted.fetch_add(1ull, std::memory_order_relaxed);
        }
    };

    try {
        const auto sameHeap = [visibleHeap](const auto& retained) { return retained.native == visibleHeap; };
        auto& heaps = self->boundDescriptorHeaps;
        const auto existing = std::find_if(heaps.begin(), heaps.end(), sameHeap);
        if (existing == heaps.end() || existing->owner.Get() == visibleHeap) {
            // This clear may install the view heap without a SetDescriptorHeapsX
            // call. Keep the title registration, including the slot metadata.
            const auto titleOwner = self->descriptors->AcquireTitleHeapOwner(visibleHeap);
            if (existing == heaps.end()) {
                heaps.emplace_back(visibleHeap, titleOwner.Get());
                MarkListDirty(self, kDirtyDescHeaps);
            } else if (titleOwner) {
                existing->owner = titleOwner;
            }
        }
        if (lease) {
            if (self->AppendDynamicTableLeaseUnique(lease) == UINT_MAX) {
                fail(E_OUTOFMEMORY);
                return;
            }
        }
    } catch (const std::bad_alloc&) {
        fail(E_OUTOFMEMORY);
        return;
    }
    if (!RetainTransferResourceDedup(*self, targetRes)) {
        fail(E_OUTOFMEMORY);
        return;
    }
    self->NotifyIndirectClampBarrierOrWrite(targetRes);
    if (isShadow && shadowEntry.sourceNativeResource) {
        self->NotifyIndirectClampBarrierOrWrite(shadowEntry.sourceNativeResource.Get());
    }

    bool heapAlreadyBound = false;
    for (UINT i = 0u; i < self->activeDesktopDescriptorHeapCount; ++i) {
        if (self->activeDesktopDescriptorHeaps[i] == visibleHeap) {
            heapAlreadyBound = true;
            break;
        }
    }
    std::array<ID3D12DescriptorHeap*, 2> prevHeaps{};
    UINT prevCount = 0u;
    bool tempBoundHeaps = false;
    if (!heapAlreadyBound) {
        prevCount = self->activeDesktopDescriptorHeapCount;
        for (UINT i = 0u; i < prevCount && i < 2u; ++i) {
            prevHeaps[i] = self->activeDesktopDescriptorHeaps[i];
        }
        ID3D12DescriptorHeap* samplerHeap = nullptr;
        for (UINT i = 0u; i < prevCount && i < 2u; ++i) {
            if (prevHeaps[i] && prevHeaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                samplerHeap = prevHeaps[i];
                break;
            }
        }
        ID3D12DescriptorHeap* tempHeaps[2]{visibleHeap, samplerHeap};
        const UINT tempCount = samplerHeap ? 2u : 1u;
        self->desktop->SetDescriptorHeaps(tempCount, tempHeaps);
        tempBoundHeaps = true;
    }

    if (side) {
        FlushPendingBarriersLocked(self, *side);
    }
    self->PushRecentOpTrace(
        6u, nullptr, IsFloat ? 1u : 0u, static_cast<UINT32>(effectiveFormat), numRects,
        gpuHandle.ptr, static_cast<UINT8>((isShadow ? 1u : 0u) | (emitAsRawUintBits ? 2u : 0u)));
    const auto markClearWrite = [&](ID3D12Resource* resource, UINT64 offset = 0ull) noexcept {
        if (targetIsBuffer) {
            // Migration receives these ranges only when this recording is submitted.
            const bool conditional = side && side->predicationBuffer;
            for (const auto& range : bufferRanges) {
                (void)self->MarkBufferCopyWrite(resource, offset + range.begin, offset + range.end, conditional);
                if (FAILED(self->recordingStatus)) break;
            }
        } else {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(resource);
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(self->mappedTexReadbackWrites, resource);
        }
    };
    if (isShadow) {
        const bool canShadowSync = shadowEntry.sourceNativeResource != nullptr;
        if (canShadowSync) {
            if (!RetainTransferResourceDedup(*self, shadowEntry.sourceNativeResource.Get())) {
                if (tempBoundHeaps) {
                    if (prevCount > 0u) {
                        self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
                    }
                    self->desktopGraphicsRootClobbered = true;
                    self->desktopGfxCache.InvalidateHeapsAndRoot();
                    self->computeRecording.InvalidateDesktopPipeline();
                }
                fail(E_OUTOFMEMORY);
                return;
            }
            if (shadowEntry.isDepthStencil) self->RestoreTextureStates();
            else RestoreTrackedTexture(*self, shadowEntry.sourceNativeResource.Get());
            bool clobbered = false;
            const bool synced = self->descriptors->RecordUavShadowPreSync(
                self->desktop.Get(), shadowEntry, D3D12_RESOURCE_STATE_COMMON,
                targetIsBuffer ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                &self->transferResources, &clobbered, {},
                DepthTwinPipelineStatisticsConflict(*self, shadowEntry.isDepthStencil));
            if (clobbered) {
                cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
                if (tempBoundHeaps) {
                    ID3D12DescriptorHeap* sampler = nullptr;
                    for (UINT i = 0u; i < prevCount && i < 2u; ++i) {
                        if (prevHeaps[i] && prevHeaps[i]->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
                            sampler = prevHeaps[i];
                        }
                    }
                    ID3D12DescriptorHeap* heaps[]{visibleHeap, sampler};
                    self->desktop->SetDescriptorHeaps(sampler ? 2u : 1u, heaps);
                }
            }
            if (!synced) {
                if (tempBoundHeaps) {
                    if (prevCount > 0u) {
                        self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
                    }
                    self->desktopGraphicsRootClobbered = true;
                    self->desktopGfxCache.InvalidateHeapsAndRoot();
                    self->computeRecording.InvalidateDesktopPipeline();
                }
                fail(DXGI_ERROR_UNSUPPORTED);
                return;
            }
        }
        if (targetIsBuffer) {
            D3D12_RESOURCE_BARRIER toUav{};
            toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toUav.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            self->desktop->ResourceBarrier(1u, &toUav);
        }
        emitDesktopClear();
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = targetRes;
        self->desktop->ResourceBarrier(1u, &uavBarrier);
        bool shadowCopiedBack = false;
        if (canShadowSync) {
            bool clobbered = false;
            const bool copiedBack = self->descriptors->RecordUavShadowPostSync(
                self->desktop.Get(), shadowEntry, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &self->transferResources, &clobbered,
                {}, shadowEntry.isDepthStencil && DepthTwinSyncRequiresCopy(*self),
                DepthTwinPipelineStatisticsConflict(*self, shadowEntry.isDepthStencil), bufferRanges);
            shadowCopiedBack = copiedBack;
            if (clobbered) {
                cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            }
            if (!copiedBack) fail(DXGI_ERROR_UNSUPPORTED);
        }
        if (targetIsBuffer) {
            D3D12_RESOURCE_BARRIER toCommon{};
            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCommon.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
            self->desktop->ResourceBarrier(1u, &toCommon);
        }
        markClearWrite(targetRes);
        if (shadowCopiedBack && shadowEntry.sourceNativeResource) {
            markClearWrite(shadowEntry.sourceNativeResource.Get(), shadowEntry.srcByteOffset);
        }
        if (!targetIsBuffer && shadowCopiedBack && unwrappedTitleRes && unwrappedTitleRes != targetRes &&
            unwrappedTitleRes != shadowEntry.sourceNativeResource.Get()) {
            markClearWrite(unwrappedTitleRes);
        }
    } else {
        // In TranslatedOnlyMode, buffers rely on D3D12 implicit promotion from COMMON and
        // ExecuteCommandLists decay back to COMMON. Emitting an explicit COMMON->UAV transition
        // on a buffer already promoted earlier in this command list violates D3D12 state tracking.
        // Emit a targeted UAV barrier for ordering instead, while keeping COMMON<->UAV transitions
        // for kScarlettClearRestoreCommon textures (which cannot implicitly promote).
        const bool translatedBufferUav = targetIsBuffer;
        const bool transitionToUav = !translatedBufferUav &&
            (self->textureStates.IsTracked(targetRes) || HasClearRestoreCommonTag(targetRes, side));
        if (transitionToUav) {
            // The descriptor selects one mip and may cover several slices. Until
            // the clear descriptor carries that full range, track the whole texture.
            const HRESULT hr = EnsureClearTextureState(*self, *targetRes,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (FAILED(hr)) {
                if (tempBoundHeaps) {
                    if (prevCount > 0u) {
                        self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
                    }
                    self->desktopGraphicsRootClobbered = true;
                    self->desktopGfxCache.InvalidateHeapsAndRoot();
                    self->computeRecording.InvalidateDesktopPipeline();
                }
                fail(hr);
                return;
            }
        } else if (translatedBufferUav) {
            D3D12_RESOURCE_BARRIER preUav{};
            preUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            preUav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            preUav.UAV.pResource = targetRes;
            self->desktop->ResourceBarrier(1u, &preUav);
        }
        emitDesktopClear();
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = targetRes;
        if (side) {
            EnqueueNativeBarrier(self, *side, uavBarrier);
        } else {
            self->desktop->ResourceBarrier(1u, &uavBarrier);
        }
        markClearWrite(targetRes);
    }

    if (tempBoundHeaps) {
        if (prevCount > 0u) {
            self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
        } else {
            self->activeDesktopDescriptorHeaps = {};
            self->activeDesktopDescriptorHeaps[0] = visibleHeap;
            self->activeDesktopDescriptorHeapCount = 1u;
        }
        self->desktopGraphicsRootClobbered = true;
        self->desktopGfxCache.InvalidateHeapsAndRoot();
        self->computeRecording.InvalidateDesktopPipeline();
    }
}

} // namespace

void STDMETHODCALLTYPE ScarlettCommandList::WriteFrameMarkerX(ScarlettCommandList* self, UINT_PTR address, UINT32 value,
                                                              UINT mode, UINT flags)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    // Accept GDKX flush/immediate flags conservatively; desktop command ordering
    // enforces synchronization at submission/retirement boundaries.
    (void)flags;
    if (!self->poolView || self->closed) {
        self->RecordFailure("WriteFrameMarkerX", 0x238, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            address, value, mode);
        return;
    }
    UINT64 resolved = 0ull;
    bool deferred = false;
    const HRESULT hr = RecordFrameValue(*self, address, value, /*isDword=*/true, resolved, deferred);
    if (FAILED(hr)) {
        self->RecordFailure("WriteFrameMarkerX", 0x238, _ReturnAddress(), hr, address, value, mode);
    }
    cmdlist_telemetry::IncFrameMarkers();
}

void STDMETHODCALLTYPE ScarlettCommandList::WriteCompletionX(ScarlettCommandList* self, UINT_PTR address, UINT event,
                                                             UINT64 value, UINT mode)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (!self->poolView || self->closed) {
        self->RecordFailure("WriteCompletionX", 0x250, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            address, event, mode);
        return;
    }
    // Slot 0x250 on Scarlett is Wait64BitValueFromMemory(address, comparison, refValue, flags).
    // Never overwrite memory here; record the wait for cross-queue GPU ordering at submission time.
    const HRESULT hr = RecordValueWait(self, address, event, value, ~0ull, mode, true);
    if (FAILED(hr)) {
        self->RecordFailure("WaitValue64X", 0x250, _ReturnAddress(), hr, address, event, mode);
        return;
    }
    cmdlist_telemetry::IncCompletions();
    static std::atomic<uint64_t> s_wait64Trace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_wait64Trace, false)) {
        pc_compat::Trace("[pc_compat] Scarlett WaitValue64X cmp=%u flags=%u addr=0x%llX ref=%llu",
                         event, mode, static_cast<unsigned long long>(address),
                         static_cast<unsigned long long>(value));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::WriteTimestampX(ScarlettCommandList* self, UINT_PTR address,
                                                            UINT64 word1, UINT64 word2, UINT selector)
{
    const auto traceValueWrite = [&](UINT64 resolved, HRESULT hr, bool deferred) noexcept {
        sync_diag::Note(sync_diag::RecordValue64, sync_diag::Ptr(self), sync_diag::Ptr(self->desktop.Get()),
            self->recordingGeneration, resolved, word1, static_cast<UINT32>(hr), deferred);
    };
    if (FAILED(self->recordingStatus)) {
        // Preserve the attempted publication for a recording that was already
        // rejected. This correlates a later wait with the original error.
        if (selector == 0u && sync_diag::ActiveRing()) {
            traceValueWrite(pc_compat::TranslateScarlettUmaAlias(address), self->recordingStatus, false);
        }
        return;
    }
    if (selector == 0u) {
        const auto type = GetCachedListType(self);
        bool deferred = false;
        UINT64 resolved = 0ull;
        HRESULT hr = DXGI_ERROR_INVALID_CALL;
        if (!self->closed && (type == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                              type == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
            hr = RecordFrameValue(*self, address, word1, /*isDword=*/false, resolved, deferred);
        }
        if (FAILED(hr)) {
            self->RecordFailure("WriteFrameValue64X", 0x240, _ReturnAddress(), hr, address, word2);
        }
        traceValueWrite(resolved, hr, deferred);
        cmdlist_telemetry::IncFrameMarkers();
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTimestamps);
    // Official GDKX Write64BitValueBottomOfPipeX passes 32-bit D3D12XBOX_FLUSH in r9d;
    // mask upper 32 bits so caller register garbage never triggers spurious E_NOTIMPL.
    const HRESULT hr = self->closed ? DXGI_ERROR_INVALID_CALL
        : self->timestamps.Record(self->desktop.Get(), address, word1,
                                  static_cast<UINT32>(word2), selector, 0u,
                                  true);
    if (FAILED(hr)) {
        self->RecordFailure("WriteTimestampX", 0x240, _ReturnAddress(), hr, address, selector);
    }
    cmdlist_telemetry::IncTimestamps();
    static std::atomic<uint64_t> s_tsRecTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_tsRecTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett timestamp recording selector=%u -> 0x%08lX",
                         selector, static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ClearRenderTargetX(ScarlettCommandList* self, SIZE_T target, const float* color,
                                                               UINT rectCount, const D3D12_RECT* rects)
{
    if (!self) {
        return;
    }
    self->RecordStartupClear(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 0x1A0, _ReturnAddress(), target, "clear RTV",
        [&](const pc_compat::ScarlettClearView& view) -> HRESULT {
            std::array<float, 4> values{};
            if (!color ||
                !FastSehCopyCurrentProcessMemory(values.data(), color, sizeof(values))) {
                return E_INVALIDARG;
            }
            std::array<D3D12_RECT, kStackClearRects> stackRects{};
            std::vector<D3D12_RECT> heapRects;
            const D3D12_RECT* rectPtr = nullptr;
            const HRESULT rectHr = CopyAndValidateClearRects(rectCount, rects, stackRects, heapRects, rectPtr);
            if (FAILED(rectHr)) {
                return rectHr;
            }
            CommandListCoreSideState* const side = GetOrCreateSideState(self);
            D3D12_RESOURCE_DESC rtDesc{};
            HRESULT hr = ValidateClearViewFast(self, side, view, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, rtDesc);
            if (FAILED(hr)) {
                return hr;
            }
            if (!pc_compat::scarlett_attachment_detail::IsCompatibleRtvClearFormat(rtDesc.Format, view.format)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            // Logical RGB9E5 clears stored in a desktop surrogate must be
            // clamped to the surrogate range before ClearRenderTargetView;
            // the shared clamp also defines non-finite RGB handling (NaN and
            // negative values become 0, positive overflow saturates at the
            // per-channel maximum). Native FP16 logical clears and all other
            // formats pass through unchanged, as does the fourth channel.
            if (view.logicalFormat == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                (view.format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                 view.format == DXGI_FORMAT_R11G11B10_FLOAT)) {
                for (UINT channel = 0u; channel < 3u; ++channel) {
                    values[channel] = pc_compat::scarlett_resource_detail::ClampRgb9e5SurrogateClearChannel(
                        values[channel], view.format, channel);
                }
            }
            hr = RetainClearResourceFast(self->clearResources, side, view.resource.Get());
            if (FAILED(hr)) {
                return hr;
            }
            cmdlist_telemetry::IncClearRtvs();
            const bool emitTrace = ShouldEmitHotDebugTrace();
            if (emitTrace) {
                static std::atomic<uint32_t> s_clearDiagCount{0u};
                static std::mutex clearDiagMutex;
                static std::unordered_set<ID3D12Resource*> loggedClearRts;
                bool doLog = false;
                if (s_clearDiagCount.load(std::memory_order_relaxed) < 16u) {
                    std::lock_guard<std::mutex> lock(clearDiagMutex);
                    if (loggedClearRts.size() < 16u && loggedClearRts.insert(view.resource.Get()).second) {
                        s_clearDiagCount.store(static_cast<uint32_t>(loggedClearRts.size()), std::memory_order_relaxed);
                        doLog = true;
                    }
                }
                if (doLog && view.resource) {
                    pc_compat::Trace("[pc_compat][clear_rtv] res=%p(%llux%u,f=%u) rgba=(%.3f,%.3f,%.3f,%.3f)",
                                     view.resource.Get(), static_cast<unsigned long long>(rtDesc.Width), rtDesc.Height,
                                     static_cast<UINT>(rtDesc.Format), values[0], values[1], values[2], values[3]);
                }
            }
            if (view.resource && self->activePassShared && emitTrace) {
                static std::atomic<uint64_t> s_sceneClearDiag{0};
                if (s_sceneClearDiag.load(std::memory_order_relaxed) < 8u) {
                    auto hdrRt = self->activePassShared->SnapshotHdrSceneTarget();
                    ComPtr<ID3D12Resource> gb0, gb1, gb2, gbDsv;
                    DXGI_FORMAT f0 = DXGI_FORMAT_UNKNOWN, f1 = DXGI_FORMAT_UNKNOWN, f2 = DXGI_FORMAT_UNKNOWN, fd = DXGI_FORMAT_UNKNOWN;
                    self->activePassShared->SnapshotGBufferTargets(gb0, f0, gb1, f1, gb2, f2, gbDsv, fd);
                    if (view.resource.Get() == hdrRt.Get() || view.resource.Get() == gb0.Get()) {
                        const uint64_t cn = s_sceneClearDiag.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (cn <= 8u) {
                            pc_compat::Trace("[pc_compat][scene3d] ClearSceneRtv #%llu res=%p(%s) rgba=(%.3f,%.3f,%.3f,%.3f)",
                                             static_cast<unsigned long long>(cn), view.resource.Get(),
                                             view.resource.Get() == hdrRt.Get() ? "HDR" : "GB0",
                                             values[0], values[1], values[2], values[3]);
                        }
                    }
                }
            }
            const bool canTransition = !IsUploadOrReadbackHeapResource(view.resource.Get(), side);
            FlushPendingBarriersIfAny(self);
            if (canTransition && rtDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                hr = EnsureClearAttachmentState(*self, view, rtDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                std::span(&view.planeSlice, 1u));
                if (FAILED(hr)) return hr;
                self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
            } else if (canTransition) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition = {
                    view.resource.Get(),
                    D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_RENDER_TARGET
                };
                if (side) {
                    EnqueueNativeBarrier(self, *side, barrier);
                    FlushPendingBarriersLocked(self, *side);
                    self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    EnqueueNativeBarrier(self, *side, barrier);
                } else {
                    self->desktop->ResourceBarrier(1u, &barrier);
                    self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                    self->desktop->ResourceBarrier(1u, &barrier);
                }
            } else {
                self->desktop->ClearRenderTargetView(view.handle, values.data(), rectCount, rectPtr);
            }
            if (side) side->dirtyFlags |= kDirtyNativeSegmentWork;
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(view.resource.Get());
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                self->mappedTexReadbackWrites, view.resource.Get());
            return S_OK;
        });
}

void STDMETHODCALLTYPE ScarlettCommandList::ClearDepthStencilX(ScarlettCommandList* self, SIZE_T target, D3D12_CLEAR_FLAGS flags,
                                                               float depth, UINT8 stencil, UINT rectCount, const D3D12_RECT* rects)
{
    if (!self) {
        return;
    }
    self->RecordStartupClear(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 0x198, _ReturnAddress(), target, "clear DSV",
        [&](const pc_compat::ScarlettClearView& view) -> HRESULT {
            std::array<D3D12_RECT, kStackClearRects> stackRects{};
            std::vector<D3D12_RECT> heapRects;
            const D3D12_RECT* rectPtr = nullptr;
            const HRESULT rectHr = CopyAndValidateClearRects(rectCount, rects, stackRects, heapRects, rectPtr);
            if (FAILED(rectHr)) {
                return rectHr;
            }
            CommandListCoreSideState* const side = GetOrCreateSideState(self);
            D3D12_RESOURCE_DESC d{};
            HRESULT hr = ValidateClearViewFast(self, side, view, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, d);
            if (FAILED(hr)) {
                return hr;
            }
            const auto typeless = pc_compat::scarlett_attachment_detail::TypelessDepthFormat(view.format);
            if (typeless == DXGI_FORMAT_UNKNOWN || (view.format != d.Format && typeless != d.Format)) {
                return DXGI_ERROR_UNSUPPORTED;
            }
            constexpr UINT allowedClear = D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL;
            const bool hasStencil = view.format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
                                    view.format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            const UINT requested = static_cast<UINT>(flags);
            UINT masked = requested & allowedClear;
            if ((requested & ~allowedClear) != 0u && ShouldEmitHotDebugTrace()) {
                pc_compat::Trace("[pc_compat][clear_dsv] ignored unknown title clear flags 0x%X",
                                 requested & ~allowedClear);
            }
            if ((view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) {
                masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_DEPTH);
            }
            if (!hasStencil || (view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0) {
                masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_STENCIL);
            }
            const D3D12_CLEAR_FLAGS effectiveFlags = static_cast<D3D12_CLEAR_FLAGS>(masked);
            if (effectiveFlags == 0) {
                // A mixed request can still clear a writable aspect. There is
                // no clear to record when every requested aspect was filtered.
                return E_INVALIDARG;
            }
            if ((effectiveFlags & D3D12_CLEAR_FLAG_DEPTH) != 0 &&
                (!std::isfinite(depth) || depth < 0.0f || depth > 1.0f)) {
                return E_INVALIDARG;
            }
            const bool clearDepth = (effectiveFlags & D3D12_CLEAR_FLAG_DEPTH) != 0;
            hr = RetainClearResourceFast(self->clearResources, side, view.resource.Get());
            if (FAILED(hr)) {
                return hr;
            }
            cmdlist_telemetry::IncClearDsvs();
            static std::atomic<uint64_t> s_dsvClearDiag{0};
            if (ShouldEmitHotDebugTrace() && d.Width >= 1920u && s_dsvClearDiag.load(std::memory_order_relaxed) < 16u) {
                const uint64_t n = s_dsvClearDiag.fetch_add(1u, std::memory_order_relaxed) + 1u;
                if (n <= 16u) {
                    pc_compat::Trace("[pc_compat][scene3d] ClearDepthStencilX #%llu dsv=%p (%llux%u fmt=%u) flags=0x%X depth=%.4f stencil=%u",
                                     static_cast<unsigned long long>(n), view.resource.Get(),
                                     static_cast<unsigned long long>(d.Width), d.Height, static_cast<UINT>(view.format),
                                     static_cast<UINT>(effectiveFlags), depth, static_cast<UINT>(stencil));
                }
            }
            FlushPendingBarriersIfAny(self);
            if (!IsUploadOrReadbackHeapResource(view.resource.Get(), side)) {
                std::array<UINT, 2u> planes{};
                UINT count = 0u;
                if (clearDepth) planes[count++] = 0u;
                if ((effectiveFlags & D3D12_CLEAR_FLAG_STENCIL) != 0) planes[count++] = 1u;
                hr = EnsureClearAttachmentState(*self, view, d, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                std::span(planes).first(count));
                if (FAILED(hr)) return hr;
            }
            self->desktop->ClearDepthStencilView(
                view.handle, effectiveFlags, clearDepth ? depth : 0.0f, stencil, rectCount, rectPtr);
            if (side) side->dirtyFlags |= kDirtyNativeSegmentWork;
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(view.resource.Get());
            return S_OK;
        });
}

void STDMETHODCALLTYPE ScarlettCommandList::SetShadingRateX(ScarlettCommandList* self, UINT rate, const UINT* combinerArgs)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    HRESULT hr = DXGI_ERROR_UNSUPPORTED;
    std::array<UINT, 2> args{};
    const bool rateValid = rate == D3D12_SHADING_RATE_1X1 || rate == D3D12_SHADING_RATE_1X2 ||
        rate == D3D12_SHADING_RATE_2X1 || rate == D3D12_SHADING_RATE_2X2 ||
        rate == D3D12_SHADING_RATE_2X4 || rate == D3D12_SHADING_RATE_4X2 || rate == D3D12_SHADING_RATE_4X4;
    if (!self->closed && GetCachedListType(self) == D3D12_COMMAND_LIST_TYPE_DIRECT && rateValid &&
        (!combinerArgs || FastSehCopyCurrentProcessMemory(args.data(), combinerArgs, sizeof(args))) &&
        args[0] <= D3D12_SHADING_RATE_COMBINER_SUM && args[1] <= D3D12_SHADING_RATE_COMBINER_SUM) {
        if (!self->cachedFeatures.initialized) {
            ComPtr<ID3D12Device> device;
            ID3D12Device* devPtr = self->cachedDesktopDevice.Get();
            if (!devPtr) {
                hr = self->desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
                if (SUCCEEDED(hr)) {
                    devPtr = device.Get();
                }
            } else {
                hr = S_OK;
            }
            if (SUCCEEDED(hr) && devPtr) {
                self->cachedFeatures = CachedDeviceFeatures::Query(devPtr);
            }
        } else {
            hr = S_OK;
        }
        const bool defaultCombiners = args[0] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH &&
                                      args[1] == D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
        if (SUCCEEDED(hr)) {
            const bool wantsSum = args[0] == D3D12_SHADING_RATE_COMBINER_SUM ||
                                  args[1] == D3D12_SHADING_RATE_COMBINER_SUM;
            const bool sumSupported = !wantsSum || self->cachedFeatures.vrsSumCombinerSupported;
            const bool tier2 = self->cachedFeatures.vrsTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2;
            if (self->cachedFeatures.vrsTier == D3D12_VARIABLE_SHADING_RATE_TIER_NOT_SUPPORTED) {
                hr = rate == D3D12_SHADING_RATE_1X1 && defaultCombiners ? S_OK : DXGI_ERROR_UNSUPPORTED;
            } else if ((!defaultCombiners && !tier2) || !sumSupported ||
                       (rate > D3D12_SHADING_RATE_2X2 && !self->cachedFeatures.vrsAdditionalShadingRates)) {
                hr = DXGI_ERROR_UNSUPPORTED;
            } else {
                CommandListCoreSideState* const side = GetOrCreateSideState(self);
                // The side state follows the guest list across native list
                // rotations. Only cache interfaces invalidated on both
                // rotation and segment split. List6 inherits the VRS API.
                ID3D12GraphicsCommandList5* list5Ptr = self->AcquireDesktopList6();
                ComPtr<ID3D12GraphicsCommandList5> tempList5;
                if (!list5Ptr) {
                    hr = self->desktop.As(&tempList5);
                    list5Ptr = tempList5.Get();
                }
                if (SUCCEEDED(hr) && list5Ptr) {
                    const D3D12_SHADING_RATE_COMBINER combiners[]{
                        static_cast<D3D12_SHADING_RATE_COMBINER>(args[0]),
                        static_cast<D3D12_SHADING_RATE_COMBINER>(args[1])};
                    list5Ptr->RSSetShadingRate(static_cast<D3D12_SHADING_RATE>(rate), tier2 ? combiners : nullptr);
                    if (side) {
                        side->hasShadingRate = true;
                        side->shadingRate = rate;
                        side->shadingRateCombiners = args;
                    }
                }
            }
        }
    }
    if (FAILED(hr)) {
        self->RecordFailure("SetShadingRateX", 0x3F0, _ReturnAddress(), hr, rate, args[0], args[1]);
    }
    static std::atomic<uint64_t> s_vrsTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_vrsTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett shading rate=%u combiners=%u,%u -> 0x%08lX",
                         rate, args[0], args[1], static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::ResourceBarrierX(
    ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("ResourceBarrierX", 0xD0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, numBarriers);
        return;
    }
    if (numBarriers == 0) {
        return;
    }
    if (!barriers) {
        self->RecordFailure("ResourceBarrierX", 0xD0, _ReturnAddress(), E_INVALIDARG, numBarriers);
        return;
    }
    // GDKX 261000 permits PREVENT_PIPELINE_FLUSH (0x10000). The host
    // deliberately keeps conservative synchronization, but unknown bits and
    // malformed split transitions must not silently become ordinary barriers.
    constexpr UINT kSplitMask = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY |
                                D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
    constexpr UINT kKnownFlags = kSplitMask | 0x00010000u;
    for (UINT i = 0; i < numBarriers; ++i) {
        const auto& barrier = barriers[i];
        const UINT flags = static_cast<UINT>(barrier.Flags);
        const UINT split = flags & kSplitMask;
        if ((flags & ~kKnownFlags) != 0u || split == kSplitMask ||
            (split != 0u && barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)) {
            self->RecordFailure("ResourceBarrierX", 0xD0, _ReturnAddress(),
                (flags & ~kKnownFlags) ? E_NOTIMPL : E_INVALIDARG, numBarriers, flags);
            return;
        }
    }
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    // Fast zero-EH-frame path for common single barriers on already-verified/retained resources.
    if (numBarriers == 1u && side) {
        const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, *side);
        const D3D12_RESOURCE_BARRIER& src = barriers[0];
        if (src.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            D3D12_RESOURCE_BARRIER b = src;
            if (b.Transition.pResource) {
                ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(b.Transition.pResource);
                if (!unwrapped) {
                    return;
                }
                const auto* const resMeta = side->FindVerifiedResource(unwrapped);
                if ((resMeta && resMeta->retainedInTransfer) ||
                    (IsRecentlyRetainedResource(self->transferResources, unwrapped) &&
                     (self->cachedDesktopDevice != nullptr || resMeta != nullptr))) {
                    if (!resMeta) {
                        side->RecordVerifiedResource(unwrapped, nullptr, true);
                    }
                    b.Transition.pResource = unwrapped;
                    InvalidateAliasSourceForBarrier(b);
                    NoteMappedTextureReadbackBarrierWrite(self, b);
                    bool needsTwinGlobalUav = false;
                    const TransitionBarrierAction action =
                        ClassifyAndSanitizeTransitionBarrier(
                            side, unwrapped, listType, b, &needsTwinGlobalUav);
                    if (action == TransitionBarrierAction::Skip) {
                        return;
                    }
                    if (action == TransitionBarrierAction::ConvertToTargetedUav) {
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = unwrapped;
                            PrepareNativeBarrier(*self, uavBarrier);
                            EnqueueNativeBarrier(self, *side, uavBarrier);
                            g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
                            g_barrierCounters.rbTargetedUav.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        cmdlist_telemetry::IncBarriers();
                        return;
                    }
                    if (action == TransitionBarrierAction::ConvertToGlobalUav) {
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = nullptr;
                            pc_compat::gpu_pass_profiler::NoteScope(
                                self->gpuPassProfileLease.Get(), self->desktop.Get(),
                                pc_compat::gpu_pass_profiler::PassKind::GlobalBarrier);
                            // Notify only the known transitioned resource so non-UAV textures
                            // or unrelated buffers do not break an active indirect clamp batch.
                            self->NotifyIndirectClampBarrierOrWrite(unwrapped);
                            EnqueueNativeBarrier(self, *side, uavBarrier, /*notifyIndirectClamp=*/false);
                            g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
                            g_barrierCounters.rbGlobalUav.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        cmdlist_telemetry::IncBarriers();
                        return;
                    }
                    self->hasUnrestoredDefaultWrite = true;
                    PrepareNativeBarrier(*self, b);
                    if (needsTwinGlobalUav && listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                        D3D12_RESOURCE_BARRIER twinUav{};
                        twinUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        twinUav.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                        twinUav.UAV.pResource = nullptr;
                        EnqueueNativeBarrier(self, *side, twinUav, /*notifyIndirectClamp=*/false);
                        g_barrierCounters.rbGlobalUav.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    cmdlist_barrier_state::NoteStatefulResourceTransition(
                        *self, unwrapped, b.Transition.Subresource, b.Transition.StateAfter, b.Flags);
                    EnqueueNativeBarrier(self, *side, b);
                    g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
                    return;
                }
            }
        } else if (src.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                return;
            }
            D3D12_RESOURCE_BARRIER b = src;
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (!b.UAV.pResource) {
                InvalidateAliasSourceForBarrier(b);
                EnqueueNativeBarrier(self, *side, b);
                g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
                g_barrierCounters.rbGlobalUav.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
            ID3D12Resource* const unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(b.UAV.pResource);
            if (!unwrapped) {
                return;
            }
            const auto* const resMeta = side->FindVerifiedResource(unwrapped);
            if (resMeta && resMeta->retainedInTransfer) {
                if (IsUploadOrReadbackHeapResource(unwrapped, side)) {
                    return;
                }
                b.UAV.pResource = unwrapped;
                InvalidateAliasSourceForBarrier(b);
                NoteMappedTextureReadbackBarrierWrite(self, b);
                PrepareNativeBarrier(*self, b);
                EnqueueNativeBarrier(self, *side, b);
                g_barrierCounters.rbCalls.fetch_add(1ull, std::memory_order_relaxed);
                g_barrierCounters.rbTargetedUav.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
        }
    }
    ResourceBarrierSlowPath(self, side, numBarriers, barriers, _ReturnAddress());
}

void STDMETHODCALLTYPE ScarlettCommandList::BarrierX(
    ScarlettCommandList* self, UINT32 numBarrierGroups, const void* barrierGroups)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, numBarrierGroups);
        return;
    }
    if (numBarrierGroups == 0) {
        return;
    }
    if (!barrierGroups) {
        self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG, numBarrierGroups);
        return;
    }
    const bool emitTrace = ShouldEmitHotDebugTrace();
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    if (!self->desktop || !side) {
        self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), side ? E_POINTER : E_OUTOFMEMORY, numBarrierGroups);
        return;
    }
    // Device reports EnhancedBarriersSupported=FALSE to the title and all host
    // resources/barriers use the legacy ResourceBarrier() state model. Never
    // mix ID3D12GraphicsCommandList7::Barrier() into a legacy ResourceBarrier()
    // list (causes DXGI_ERROR_DEVICE_HUNG on desktop drivers).
    static_assert(sizeof(ScarlettBarrierGroup) == sizeof(D3D12_BARRIER_GROUP));
    static_assert(sizeof(D3D12_GLOBAL_BARRIER) == 16u);
    static_assert(sizeof(D3D12_TEXTURE_BARRIER) == 64u);
    static_assert(sizeof(D3D12_BUFFER_BARRIER) == 40u);

    auto isWriteAccess = [](D3D12_BARRIER_ACCESS access) noexcept -> bool {
        return barrier_contract::IsEnhancedWriteAccess(access);
    };
    auto isTextureWriteAccess = [](D3D12_BARRIER_ACCESS access) noexcept -> bool {
        return barrier_contract::IsEnhancedTextureWriteAccess(access);
    };
    auto isWriteLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        return barrier_contract::IsEnhancedWriteLayout(desktopLayout);
    };
    auto isUavOrCopyLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        return barrier_contract::IsEnhancedUavOrCopyWriteLayout(desktopLayout);
    };
    auto isCommonLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        return barrier_contract::IsEnhancedCommonLayout(desktopLayout);
    };

    auto& aliasReg = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    const bool hasActiveAliasTwins = aliasReg.HasActiveTwins();
    UINT32 globalCount = 0;
    UINT32 textureCount = 0;
    UINT32 bufferCount = 0;
    UINT32 targetedUavEmitted = 0;
    UINT32 aliasInvalidated = 0;
    UINT32 aliasedPoolBarriers = 0;
    UINT32 legacyLayouts = 0;
    UINT32 globalUavEmitted = 0;
    UINT32 syncAfterNoneSynced = 0;
    UINT32 droppedRtDsTex = 0;
    UINT32 intraCallCoalesced = 0;
    bool globReasonGlobal = false;
    bool globReasonUnmatBuf = false;
    bool globReasonNonUavTex = false;
    bool globReasonNonUavBuf = false;
    bool needGlobalUav = false;
    bool needGlobalAliasing = false;
    // Decouple global UAV ordering from unknown texture alias-twin invalidation
    // and unknown buffer indirect-clamp invalidation so buffer barriers, non-UAV
    // texture barriers, and WAR/read-only global barriers do not trigger global
    // alias-twin copy storms or break unrelated indirect clamp batches.
    bool needUnknownAliasInvalidation = false;
    bool needUnknownIndirectClampInvalidation = false;
    bool retainedAnyTransfer = false;
    const bool profP04 = IsPhaseProfileEnabledFast();
    const UINT64 bxProfT0 = profP04 ? QueryPerfNow() : 0ull;
    size_t bxComparisons = 0u;
    std::array<ID3D12Resource*, 32u> emittedTargetedUavs{};
    uint32_t emittedTargetedUavCount = 0u;
    const auto resetTargetedUavWindow = [&]() noexcept {
        emittedTargetedUavCount = 0u;
    };
    const auto tryEmitTargetedUavDedup = [&](ID3D12Resource* res, bool prepareTex) noexcept -> bool {
        if (!res || listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return true;
        }
        if (prepareTex && self->textureStates.IsTracked(res) &&
            self->textureStates.Lookup(res) != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            RestoreTrackedTexture(*self, res);
        }
        if (needGlobalUav) {
            ++intraCallCoalesced;
            return true;
        }
        for (uint32_t k = 0u; k < emittedTargetedUavCount; ++k) {
            if (emittedTargetedUavs[k] == res) {
                if (profP04) {
                    bxComparisons += static_cast<size_t>(k) + 1u;
                }
                ++intraCallCoalesced;
                return true;
            }
        }
        if (profP04) {
            bxComparisons += static_cast<size_t>(emittedTargetedUavCount);
        }
        if (!RetainTransferResourceDedup(*self, res)) {
            return false;
        }
        retainedAnyTransfer = true;
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = res;
        if (prepareTex) {
            PrepareNativeBarrier(*self, uavBarrier);
        }
        EnqueueNativeBarrier(self, *side, uavBarrier, /*notifyIndirectClamp=*/false);
        ++targetedUavEmitted;
        if (emittedTargetedUavCount < emittedTargetedUavs.size()) {
            emittedTargetedUavs[emittedTargetedUavCount++] = res;
        }
        return true;
    };
    const auto flushFallbackOrdering = [&] {
        if (std::exchange(needUnknownAliasInvalidation, false) && hasActiveAliasTwins) {
            aliasReg.MarkAllActiveSourcesWritten();
            ++aliasInvalidated;
        }
        if (std::exchange(needUnknownIndirectClampInvalidation, false)) {
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
        const bool emitGlobalAlias = std::exchange(needGlobalAliasing, false);
        if (!std::exchange(needGlobalUav, false) || listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return;
        }
        resetTargetedUavWindow();
        if (emitGlobalAlias) {
            D3D12_RESOURCE_BARRIER aliasBarrier{};
            aliasBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            aliasBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            aliasBarrier.Aliasing.pResourceBefore = nullptr;
            aliasBarrier.Aliasing.pResourceAfter = nullptr;
            PrepareNativeBarrier(*self, aliasBarrier);
            EnqueueNativeBarrier(self, *side, aliasBarrier, /*notifyIndirectClamp=*/false);
            ++aliasedPoolBarriers;
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = nullptr;
        pc_compat::gpu_pass_profiler::NoteScope(
            self->gpuPassProfileLease.Get(), self->desktop.Get(),
            pc_compat::gpu_pass_profiler::PassKind::GlobalBarrier);
        EnqueueNativeBarrier(self, *side, barrier, /*notifyIndirectClamp=*/false);
        ++globalUavEmitted;
    };
    const UINT32 totalGroups = numBarrierGroups;
    const auto* const rawGroups = static_cast<const ScarlettBarrierGroup*>(barrierGroups);
    for (UINT32 gBase = 0u; gBase < totalGroups; ) {
        const UINT32 chunkGroups = (std::min)(16u, totalGroups - gBase);
        ScarlettBarrierGroup inspected[16]{};
        if (!FastSehCopyCurrentProcessMemory(
                inspected, rawGroups + gBase,
                static_cast<SIZE_T>(chunkGroups) * sizeof(ScarlettBarrierGroup))) {
            self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG, numBarrierGroups,
                                reinterpret_cast<UINT_PTR>(barrierGroups));
            return;
        }
        for (UINT32 i = 0u; i < chunkGroups; ++i) {
            const auto& g = inspected[i];
            if (g.type > D3D12_BARRIER_TYPE_BUFFER || (g.numBarriers != 0u && !g.barriers)) {
                self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG,
                                    numBarrierGroups, g.type, g.numBarriers);
                return;
            }
            if (g.type == D3D12_BARRIER_TYPE_GLOBAL) globalCount += g.numBarriers;
            else if (g.type == D3D12_BARRIER_TYPE_TEXTURE) textureCount += g.numBarriers;
            else bufferCount += g.numBarriers;

            if (g.numBarriers == 0u) {
                continue;
            }
            const UINT32 capBarriers = g.numBarriers;
            if (g.type == D3D12_BARRIER_TYPE_GLOBAL) {
                const auto* const srcArr = static_cast<const D3D12_GLOBAL_BARRIER*>(g.barriers);
                const auto globalDone = [&]() noexcept -> bool {
                    return needGlobalUav && needGlobalAliasing && needUnknownIndirectClampInvalidation &&
                           (!hasActiveAliasTwins || needUnknownAliasInvalidation);
                };
                if (globalDone() || listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                    continue;
                }
                for (UINT32 bBase = 0u; bBase < capBarriers && !globalDone(); ) {
                    const UINT32 cnt = (std::min)(32u, capBarriers - bBase);
                    D3D12_GLOBAL_BARRIER items[32]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_GLOBAL_BARRIER))) {
                        needGlobalUav = true;
                        needGlobalAliasing = true;
                        globReasonGlobal = true;
                        needUnknownAliasInvalidation = true;
                        needUnknownIndirectClampInvalidation = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& gb = items[j];
                        const auto norm = barrier_contract::NormalizeEnhancedBarrierPair(
                            D3D12_BARRIER_LAYOUT_COMMON, gb.AccessBefore, gb.SyncBefore,
                            D3D12_BARRIER_LAYOUT_COMMON, gb.AccessAfter, gb.SyncAfter,
                            /*isTexture=*/false, /*isDepthStencil=*/false);
                        RecordNormalizedPairTelemetry(norm);
                        if (norm.splitKind == barrier_contract::EnhancedSplitKind::Begin ||
                            norm.before.sync == D3D12_BARRIER_SYNC_NONE) {
                            continue;
                        }
                        const bool endSplit =
                            (norm.splitKind == barrier_contract::EnhancedSplitKind::End);
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = true;
                        } else if (norm.after.sync == D3D12_BARRIER_SYNC_NONE) {
                            // Keep write-release synchronization across batched ExecuteCommandLists
                            // (where the next list's SyncBefore==NONE acquire is skipped).
                            needsSync = isWriteAccess(norm.before.access) ||
                                        norm.before.access == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            const bool commonGlobal =
                                norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                                norm.after.access == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                norm.before.access == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                norm.after.access == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            const bool indirectAfter =
                                norm.after.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                ((static_cast<uint32_t>(norm.after.access) &
                                  static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                            needsSync = isWriteAccess(norm.before.access) ||
                                        isWriteAccess(norm.after.access) ||
                                        commonGlobal || execOnly || indirectAfter;
                        }
                        if (needsSync) {
                            needGlobalUav = true;
                            needGlobalAliasing = true;
                            globReasonGlobal = true;
                            needUnknownIndirectClampInvalidation = true;
                            if (endSplit || isTextureWriteAccess(norm.before.access) ||
                                norm.before.access == D3D12_BARRIER_ACCESS_COMMON) {
                                needUnknownAliasInvalidation = true;
                            }
                            if (globalDone()) {
                                break;
                            }
                        }
                    }
                    bBase += cnt;
                }
            } else if (g.type == D3D12_BARRIER_TYPE_TEXTURE) {
                const auto* const srcArr = static_cast<const D3D12_TEXTURE_BARRIER*>(g.barriers);
                for (UINT32 bBase = 0u; bBase < capBarriers; ) {
                    const UINT32 cnt = (std::min)(16u, capBarriers - bBase);
                    D3D12_TEXTURE_BARRIER items[16]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_TEXTURE_BARRIER))) {
                        needGlobalUav = true;
                        globReasonNonUavTex = true;
                        needUnknownAliasInvalidation = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& tb = items[j];
                        if ((static_cast<UINT>(tb.LayoutBefore) > 32u && tb.LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED) ||
                            (static_cast<UINT>(tb.LayoutAfter) > 32u && tb.LayoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED)) {
                            self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_INVALIDARG,
                                                static_cast<UINT>(tb.LayoutBefore), static_cast<UINT>(tb.LayoutAfter));
                            return;
                        }
                        const D3D12_BARRIER_LAYOUT rawDesktopBefore =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutBefore);
                        const D3D12_BARRIER_LAYOUT rawDesktopAfter =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutAfter);
                        const bool prelimBeginSplit = (tb.SyncAfter == D3D12_BARRIER_SYNC_SPLIT &&
                                                       tb.SyncBefore != D3D12_BARRIER_SYNC_SPLIT);
                        const bool aliasEntryTrigger =
                            (rawDesktopBefore == D3D12_BARRIER_LAYOUT_UNDEFINED ||
                             (static_cast<UINT>(tb.Flags) &
                              static_cast<UINT>(D3D12_TEXTURE_BARRIER_FLAG_DISCARD)) != 0u) &&
                            rawDesktopAfter != D3D12_BARRIER_LAYOUT_UNDEFINED;
                        ComPtr<pc_compat::ScarlettResource> proxy;
                        ID3D12Resource* unwrapped = nullptr;
                        bool isAliasedPool = false;
                        if (tb.pResource) {
                            proxy = pc_compat::ScarlettResource::AcquireFromResource(tb.pResource);
                            if (proxy) {
                                unwrapped = proxy->NativeResourceIfMaterialized();
                                if (!unwrapped && aliasEntryTrigger && !prelimBeginSplit &&
                                    listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                                    proxy->IsAliasedPoolCandidate()) {
                                    unwrapped = proxy->EnsureNative();
                                }
                                isAliasedPool = proxy->IsAliasedPoolResource();
                            } else {
                                unwrapped = tb.pResource;
                                if (aliasEntryTrigger && !prelimBeginSplit &&
                                    listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                                    isAliasedPool =
                                        pc_compat::ScarlettResource::IsNativeAliasedPoolResource(unwrapped);
                                }
                            }
                        }
                        const bool isDepthStencil =
                            unwrapped ? IsDepthStencilResourceCached(unwrapped, side) : false;
                        const bool allowsUav =
                            unwrapped ? ResourceAllowsUavCached(unwrapped, side) : false;
                        const auto norm = barrier_contract::NormalizeEnhancedBarrierPair(
                            tb.LayoutBefore, tb.AccessBefore, tb.SyncBefore,
                            tb.LayoutAfter, tb.AccessAfter, tb.SyncAfter,
                            /*isTexture=*/true, isDepthStencil);
                        RecordNormalizedPairTelemetry(norm);

                        const D3D12_BARRIER_LAYOUT layoutBefore = norm.before.layout;
                        const D3D12_BARRIER_LAYOUT layoutAfter = norm.after.layout;
                        const bool beginSplit =
                            (norm.splitKind == barrier_contract::EnhancedSplitKind::Begin);
                        const bool endSplit =
                            (norm.splitKind == barrier_contract::EnhancedSplitKind::End);
                        const bool depthTwinUav =
                            norm.before.remappedDepthUavLayout || norm.after.remappedDepthUavLayout;

                        const bool priorWrite =
                            norm.before.sync != D3D12_BARRIER_SYNC_NONE &&
                            (isWriteAccess(norm.before.access) || isWriteLayout(layoutBefore) ||
                             norm.before.remappedDepthUavLayout);
                        const bool aliasPriorWrite =
                            priorWrite ||
                            (norm.before.sync != D3D12_BARRIER_SYNC_NONE &&
                             (norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                              (endSplit && isCommonLayout(layoutBefore))));

                        if (hasActiveAliasTwins && aliasPriorWrite) {
                            if (unwrapped) {
                                if (aliasReg.MayBeTrackedSource(unwrapped)) {
                                    aliasReg.MarkSourceWritten(unwrapped);
                                    ++aliasInvalidated;
                                }
                            } else if (!tb.pResource) {
                                needUnknownAliasInvalidation = true;
                            }
                        }
                        if (!unwrapped || IsUploadOrReadbackHeapResource(unwrapped, side)) {
                            continue;
                        }
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                            (priorWrite || isWriteAccess(norm.after.access) ||
                             isWriteLayout(layoutAfter) || depthTwinUav)) {
                            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                                self->mappedTexReadbackWrites, unwrapped);
                        }
                        const bool hasCommonTag = HasClearRestoreCommonTag(unwrapped, side);
                        if (isAliasedPool && aliasEntryTrigger && !beginSplit &&
                            listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            flushFallbackOrdering();
                            resetTargetedUavWindow();
                            if (!RetainTransferResourceDedup(*self, unwrapped)) {
                                self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_OUTOFMEMORY, numBarrierGroups);
                                return;
                            }
                            retainedAnyTransfer = true;
                            MarkListDirty(self, kDirtyTransfers);
                            RecordAliasedPoolActivationBarrier(
                                self, *side, listType, unwrapped, layoutAfter, tb, hasCommonTag);
                            ++aliasedPoolBarriers;
                            if (hasCommonTag) {
                                continue;
                            }
                        }
                        // Preserve the host's COMMON resting policy for managed textures. For
                        // stateful textures, use legacy transitions from normalized host layouts
                        // so depth-twin UAV layouts stay COMMON and split semantics stay exact.
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                            layoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                            layoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                            !hasCommonTag) {
                            const auto rawBefore = BarrierLayoutToLegacyResourceState(layoutBefore);
                            const auto rawAfter = BarrierLayoutToLegacyResourceState(layoutAfter);
                            const auto before = barrier_contract::SanitizeLegacyStateForResourceFlags(
                                SanitizeDesktopResourceStates(rawBefore, listType),
                                isDepthStencil, allowsUav);
                            const auto after = barrier_contract::SanitizeLegacyStateForResourceFlags(
                                SanitizeDesktopResourceStates(rawAfter, listType),
                                isDepthStencil, allowsUav);
                            const bool supported =
                                (before != D3D12_RESOURCE_STATE_COMMON || rawBefore == before) &&
                                (after != D3D12_RESOURCE_STATE_COMMON || rawAfter == after);
                            if (supported && before != after) {
                                const auto flags = beginSplit
                                    ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                                    : (endSplit ? D3D12_RESOURCE_BARRIER_FLAG_END_ONLY
                                                : D3D12_RESOURCE_BARRIER_FLAG_NONE);
                                flushFallbackOrdering();
                                resetTargetedUavWindow();
                                RestoreTrackedTexture(*self, unwrapped);
                                if (!RetainTransferResourceDedup(*self, unwrapped)) {
                                    self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_OUTOFMEMORY, numBarrierGroups);
                                    return;
                                }
                                MarkListDirty(self, kDirtyTransfers);
                                const HRESULT hr = RecordLegacyTextureLayoutBarrier(
                                    self, *side, tb, unwrapped, before, after, flags);
                                if (FAILED(hr)) {
                                    self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), hr, numBarrierGroups);
                                    return;
                                }
                                // Match ResourceBarrierX: a forwarded title transition leaves the
                                // managed COMMON path, so this list cannot join the read-only batch.
                                self->hasUnrestoredDefaultWrite = true;
                                ++legacyLayouts;
                                if (depthTwinUav && !beginSplit) {
                                    needGlobalUav = true;
                                    globReasonNonUavTex = true;
                                }
                                continue;
                            }
                        }
                        if (beginSplit || norm.before.sync == D3D12_BARRIER_SYNC_NONE) {
                            continue;
                        }
                        const bool commonTex =
                            norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                            norm.after.access == D3D12_BARRIER_ACCESS_COMMON;
                        const bool execOnly =
                            norm.before.access == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            norm.after.access == D3D12_BARRIER_ACCESS_NO_ACCESS;
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = isWriteLayout(layoutBefore) || isCommonLayout(layoutBefore) ||
                                        isWriteAccess(norm.after.access) || isWriteLayout(layoutAfter) ||
                                        norm.after.access == D3D12_BARRIER_ACCESS_COMMON ||
                                        depthTwinUav;
                        } else if (norm.after.sync == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = priorWrite || norm.before.access == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            needsSync = isWriteAccess(norm.before.access) ||
                                        isWriteAccess(norm.after.access) ||
                                        isWriteLayout(layoutBefore) || isWriteLayout(layoutAfter) ||
                                        commonTex || execOnly || depthTwinUav;
                        }
                        if (!needsSync) {
                            continue;
                        }
                        if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                            continue;
                        }
                        if (allowsUav) {
                            if (hasCommonTag && !endSplit && !execOnly && !commonTex) {
                                constexpr uint32_t kTexUavOrCopyOrderMask =
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);
                                const bool accessNeedsUav =
                                    (norm.before.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                     (static_cast<uint32_t>(norm.before.access) & kTexUavOrCopyOrderMask) != 0u) ||
                                    (norm.after.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                     (static_cast<uint32_t>(norm.after.access) & kTexUavOrCopyOrderMask) != 0u);
                                const bool layoutNeedsUav =
                                    isUavOrCopyLayout(layoutBefore) || isUavOrCopyLayout(layoutAfter) ||
                                    isCommonLayout(layoutBefore) || isCommonLayout(layoutAfter);
                                if (!accessNeedsUav && !layoutNeedsUav) {
                                    // Pure RT/DS <-> SRV transition on a managed COMMON-rest texture:
                                    // textureStates owns explicit RT/DS <-> COMMON transitions, so
                                    // restoring any tracked RT/DS state suffices without a UAV stall.
                                    RestoreTrackedTexture(*self, unwrapped);
                                    ++droppedRtDsTex;
                                    continue;
                                }
                            }
                            if (!tryEmitTargetedUavDedup(unwrapped, /*prepareTex=*/true)) {
                                self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_OUTOFMEMORY, numBarrierGroups);
                                return;
                            }
                        } else {
                            // Ensure tracked non-UAV textures (e.g. RT-only or Depth-Stencil)
                            // return to COMMON when an explicit BarrierX leaves their attachment
                            // layout so external passes and downstream readers see true host state.
                            if (hasCommonTag && self->textureStates.IsTracked(unwrapped) &&
                                layoutBefore != layoutAfter) {
                                RestoreTrackedTexture(*self, unwrapped);
                            }
                            // Managed non-UAV textures (RTV/DSV/MSAA/BC/sRGB) already have explicit
                            // COMMON <-> RTV/DSV transitions via textureStates; emit a global UAV
                            // barrier when a prior COPY_DEST, depth-twin UAV, resolve, split-end,
                            // or COMMON write must be ordered.
                            constexpr uint32_t kNonUavTexOrderMask =
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST);
                            const bool needsGlobalForNonUavTex =
                                depthTwinUav ||
                                endSplit ||
                                execOnly ||
                                norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                                (norm.before.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                 (static_cast<uint32_t>(norm.before.access) & kNonUavTexOrderMask) != 0u) ||
                                isUavOrCopyLayout(layoutBefore);
                            if (needsGlobalForNonUavTex) {
                                needGlobalUav = true;
                                globReasonNonUavTex = true;
                            } else {
                                ++droppedRtDsTex;
                            }
                        }
                    }
                    bBase += cnt;
                }
            } else {
                const auto* const srcArr = static_cast<const D3D12_BUFFER_BARRIER*>(g.barriers);
                if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                    continue;
                }
                for (UINT32 bBase = 0u; bBase < capBarriers; ) {
                    const UINT32 cnt = (std::min)(32u, capBarriers - bBase);
                    D3D12_BUFFER_BARRIER items[32]{};
                    if (!FastSehCopyCurrentProcessMemory(
                            items, srcArr + bBase, static_cast<SIZE_T>(cnt) * sizeof(D3D12_BUFFER_BARRIER))) {
                        needGlobalUav = true;
                        globReasonUnmatBuf = true;
                        needUnknownIndirectClampInvalidation = true;
                        break;
                    }
                    for (UINT32 j = 0u; j < cnt; ++j) {
                        const auto& bb = items[j];
                        const auto norm = barrier_contract::NormalizeEnhancedBarrierPair(
                            D3D12_BARRIER_LAYOUT_COMMON, bb.AccessBefore, bb.SyncBefore,
                            D3D12_BARRIER_LAYOUT_COMMON, bb.AccessAfter, bb.SyncAfter,
                            /*isTexture=*/false, /*isDepthStencil=*/false);
                        RecordNormalizedPairTelemetry(norm);
                        if (norm.splitKind == barrier_contract::EnhancedSplitKind::Begin) {
                            continue;
                        }
                        const bool aliasBufEntryTrigger =
                            norm.after.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            (norm.before.access == D3D12_BARRIER_ACCESS_NO_ACCESS ||
                             norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                             norm.before.sync == D3D12_BARRIER_SYNC_NONE);
                        ComPtr<pc_compat::ScarlettResource> bufProxy;
                        ID3D12Resource* unwrapped = nullptr;
                        bool isAliasedPoolBuf = false;
                        if (aliasBufEntryTrigger && bb.pResource) {
                            bufProxy = pc_compat::ScarlettResource::AcquireFromResource(bb.pResource);
                            if (bufProxy) {
                                unwrapped = bufProxy->NativeResourceIfMaterialized();
                                if (!unwrapped && bufProxy->IsAliasedPoolCandidate()) {
                                    unwrapped = bufProxy->EnsureNative();
                                }
                                isAliasedPoolBuf = bufProxy->IsAliasedPoolResource();
                            } else {
                                unwrapped = bb.pResource;
                                isAliasedPoolBuf =
                                    pc_compat::ScarlettResource::IsNativeAliasedPoolResource(unwrapped);
                            }
                            if (isAliasedPoolBuf && unwrapped &&
                                !IsUploadOrReadbackHeapResource(unwrapped, side)) {
                                flushFallbackOrdering();
                                resetTargetedUavWindow();
                                if (!RetainTransferResourceDedup(*self, unwrapped)) {
                                    self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_OUTOFMEMORY, numBarrierGroups);
                                    return;
                                }
                                retainedAnyTransfer = true;
                                MarkListDirty(self, kDirtyTransfers);
                                RecordAliasedPoolBufferActivationBarrier(self, *side, unwrapped);
                                ++aliasedPoolBarriers;
                                continue;
                            }
                        }
                        if (norm.before.sync == D3D12_BARRIER_SYNC_NONE) {
                            continue;
                        }
                        const bool endSplit =
                            (norm.splitKind == barrier_contract::EnhancedSplitKind::End);
                        const bool indirectAfter =
                            norm.after.access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            ((static_cast<uint32_t>(norm.after.access) &
                              static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = true;
                        } else if (norm.after.sync == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = isWriteAccess(norm.before.access) ||
                                        norm.before.access == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            const bool commonBuf =
                                norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                                norm.after.access == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                norm.before.access == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                norm.after.access == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            needsSync = isWriteAccess(norm.before.access) ||
                                        isWriteAccess(norm.after.access) ||
                                        commonBuf || indirectAfter || execOnly;
                        }
                        if (!needsSync) {
                            continue;
                        }
                        if (!bb.pResource) {
                            needGlobalUav = true;
                            globReasonUnmatBuf = true;
                            needUnknownIndirectClampInvalidation = true;
                            continue;
                        }
                        if (!unwrapped) {
                            unwrapped = bufProxy
                                ? bufProxy->NativeResourceIfMaterialized()
                                : pc_compat::ScarlettResource::UnwrapIfMaterialized(bb.pResource);
                        }
                        if (!unwrapped) {
                            needGlobalUav = true;
                            globReasonUnmatBuf = true;
                            needUnknownIndirectClampInvalidation = true;
                            continue;
                        }
                        if (IsUploadOrReadbackHeapResource(unwrapped, side)) {
                            continue;
                        }
                        self->NotifyIndirectClampBarrierOrWrite(unwrapped);
                        if (needGlobalUav) {
                            ++intraCallCoalesced;
                            continue;
                        }
                        if (!ResourceAllowsUavCached(unwrapped, side)) {
                            // Non-UAV buffer cannot take a targeted UAV barrier; escalate to
                            // global ordering for RAW, WAW, WAR (after write/COMMON), split-end,
                            // indirect argument, or execution-only synchronization.
                            const bool needsGlobalBufSync =
                                endSplit ||
                                isWriteAccess(norm.before.access) ||
                                isWriteAccess(norm.after.access) ||
                                norm.before.access == D3D12_BARRIER_ACCESS_COMMON ||
                                norm.after.access == D3D12_BARRIER_ACCESS_COMMON ||
                                indirectAfter ||
                                (norm.before.access == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                 norm.after.access == D3D12_BARRIER_ACCESS_NO_ACCESS);
                            if (needsGlobalBufSync) {
                                needGlobalUav = true;
                                globReasonNonUavBuf = true;
                            }
                            continue;
                        }
                        if (!tryEmitTargetedUavDedup(unwrapped, /*prepareTex=*/false)) {
                            self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), E_OUTOFMEMORY, numBarrierGroups);
                            return;
                        }
                    }
                    bBase += cnt;
                }
            }
        }
        gBase += chunkGroups;
    }
    if (retainedAnyTransfer) {
        MarkListDirty(self, kDirtyTransfers);
    }
    flushFallbackOrdering();
    if (profP04) {
        const UINT64 bxProfT1 = QueryPerfNow();
        const size_t bxInputItems =
            static_cast<size_t>(globalCount) + static_cast<size_t>(textureCount) +
            static_cast<size_t>(bufferCount);
        const size_t bxOutputBarriers =
            static_cast<size_t>(globalUavEmitted) + static_cast<size_t>(targetedUavEmitted) +
            static_cast<size_t>(aliasedPoolBarriers) + static_cast<size_t>(legacyLayouts);
        RecordBarrierCoalesceHistogramSample(
            g_barrierCoalesceProfBx,
            bxInputItems, bxOutputBarriers, static_cast<size_t>(intraCallCoalesced),
            bxComparisons, (bxProfT1 > bxProfT0) ? (bxProfT1 - bxProfT0) : 0ull);
    }
    if (intraCallCoalesced != 0u) {
        g_barrierNormAtomics.coalescedBarriers.fetch_add(
            intraCallCoalesced, std::memory_order_relaxed);
    }
    g_barrierCounters.bxCalls.fetch_add(1ull, std::memory_order_relaxed);
    if (globalCount) g_barrierCounters.bxGlobalItems.fetch_add(globalCount, std::memory_order_relaxed);
    if (textureCount) g_barrierCounters.bxTexItems.fetch_add(textureCount, std::memory_order_relaxed);
    if (bufferCount) g_barrierCounters.bxBufItems.fetch_add(bufferCount, std::memory_order_relaxed);
    if (globalUavEmitted) g_barrierCounters.bxGlobalUav.fetch_add(globalUavEmitted, std::memory_order_relaxed);
    if (targetedUavEmitted) g_barrierCounters.bxTargetedUav.fetch_add(targetedUavEmitted, std::memory_order_relaxed);
    if (syncAfterNoneSynced) g_barrierCounters.bxSyncNoneSynced.fetch_add(syncAfterNoneSynced, std::memory_order_relaxed);
    if (droppedRtDsTex) g_barrierCounters.bxDropRtDsTex.fetch_add(droppedRtDsTex, std::memory_order_relaxed);
    if (aliasedPoolBarriers) g_barrierCounters.bxAliasedPool.fetch_add(aliasedPoolBarriers, std::memory_order_relaxed);
    if (legacyLayouts) g_barrierCounters.bxLegacyLayouts.fetch_add(legacyLayouts, std::memory_order_relaxed);
    if (globalUavEmitted) {
        if (globReasonGlobal) g_barrierCounters.bxGlobFromGlobal.fetch_add(1ull, std::memory_order_relaxed);
        if (globReasonUnmatBuf) g_barrierCounters.bxGlobFromUnmatBuf.fetch_add(1ull, std::memory_order_relaxed);
        if (globReasonNonUavTex) g_barrierCounters.bxGlobFromNonUavTex.fetch_add(1ull, std::memory_order_relaxed);
        if (globReasonNonUavBuf) g_barrierCounters.bxGlobFromNonUavBuf.fetch_add(1ull, std::memory_order_relaxed);
    }
    cmdlist_telemetry::IncBarriers();
    static std::atomic<UINT64> s_calls{0};
    if (emitTrace) {
        const UINT64 seq = s_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        if (seq <= 16 || (seq & (seq - 1)) == 0) {
            pc_compat::Trace("[pc_compat] Scarlett BarrierX 0x490 seq=%llu list=%p groups=%u "
                             "global=%u tex=%u buf=%u targeted=%u globUav=%u aliasInv=%u aliasPool=%u layouts=%u",
                             static_cast<unsigned long long>(seq), self, numBarrierGroups,
                             globalCount, textureCount, bufferCount,
                             targetedUavEmitted, globalUavEmitted, aliasInvalidated,
                             aliasedPoolBarriers, legacyLayouts);
        }
    }
}

namespace cmdlist_core_detail {

namespace {

struct QueryPredicationTelemetryCounters {
    std::atomic<UINT64> beginOcclusion{0ull};
    std::atomic<UINT64> beginOther{0ull};
    std::atomic<UINT64> endOcclusion{0ull};
    std::atomic<UINT64> endTimestamp{0ull};
    std::atomic<UINT64> endOther{0ull};
    std::atomic<UINT64> resolveDirect{0ull};
    std::atomic<UINT64> resolveUploadStaged{0ull};
    std::atomic<UINT64> resolveUploadNoCpu{0ull};
    std::atomic<UINT64> resolveSkippedInvalid{0ull};
    std::atomic<UINT64> predicationSet{0ull};
    std::atomic<UINT64> predicationEqualZero{0ull};
    std::atomic<UINT64> predicationNotEqualZero{0ull};
    std::atomic<UINT64> predicationClear{0ull};
    std::atomic<UINT64> predicationUmaRefreshed{0ull};
    std::atomic<UINT64> predicationSkippedHeap{0ull};
    std::atomic<UINT64> predicationSkippedInvalid{0ull};
    std::atomic<UINT64> predicationDisabledEnv{0ull};
};

QueryPredicationTelemetryCounters g_queryPredCounters{};

bool IsHardwarePredicationEnabled() noexcept
{
    static const bool s_enabled = []() noexcept -> bool {
        wchar_t val[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_PREDICATION", val, static_cast<DWORD>(std::size(val)));
        return !(len == 1u && val[0] == L'0');
    }();
    return s_enabled;
}

bool IsOcclusionQueryType(D3D12_QUERY_TYPE type) noexcept
{
    return type == D3D12_QUERY_TYPE_OCCLUSION || type == D3D12_QUERY_TYPE_BINARY_OCCLUSION;
}

bool IsPipelineStatisticsQueryType(D3D12_QUERY_TYPE type) noexcept
{
    return type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS || type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
}

} // namespace

void STDMETHODCALLTYPE VTableBeginQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, rawType, index);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    ComPtr<ID3D12QueryHeap> nativeHeap;
    bool hasHeapCount = false;
    UINT heapCount = 0u;
    bool hasHeapType = false;
    D3D12_QUERY_HEAP_TYPE heapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    if (!IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/true) ||
        !TryAcquireQueryHeapCached(
            self, pQueryHeap, nativeHeap, hasHeapCount, heapCount, hasHeapType, heapType)) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    if (hasHeapType && !IsQueryTypeCompatibleWithHeapType(type, heapType)) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    if (hasHeapCount && index >= heapCount) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    auto* const side = GetOrCreateSideState(self);
    if (!side) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_OUTOFMEMORY, rawType, index);
        return;
    }
    // C11: the heap must be registered for submission keep-alive (and the
    // empty-recording judgement) before the native query is recorded.
    if (!RetainQueryHeapDedup(side, nativeHeap.Get())) {
        self->RecordFailure("BeginQueryX", 0xE0, _ReturnAddress(), E_OUTOFMEMORY, rawType, index);
        return;
    }
    self->desktop->BeginQuery(nativeHeap.Get(), type, index);
    ++side->openNativeQueries;
    if (IsPipelineStatisticsQueryType(type)) {
        ++side->openNativePipelineStatisticsQueries;
    }
    if (IsOcclusionQueryType(type)) {
        ++side->openNativeOcclusionQueries;
        g_queryPredCounters.beginOcclusion.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_queryPredCounters.beginOther.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void STDMETHODCALLTYPE VTableEndQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index)
{
    if (!self) {
        return;
    }
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    if (FAILED(self->recordingStatus)) {
        // Balance native query scopes after a rejected depth pass so the
        // discarded command list can still close natively and be reset.
        const auto* const side = FindSideState(self);
        if (!side || !side->depthTwinPipelineStatisticsConflict ||
            side->openNativeQueries == 0u || type == D3D12_QUERY_TYPE_TIMESTAMP) {
            return;
        }
    }
    if (!self->desktop) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, rawType, index);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    ComPtr<ID3D12QueryHeap> nativeHeap;
    bool hasHeapCount = false;
    UINT heapCount = 0u;
    bool hasHeapType = false;
    D3D12_QUERY_HEAP_TYPE heapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    if (!IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false) ||
        !TryAcquireQueryHeapCached(
            self, pQueryHeap, nativeHeap, hasHeapCount, heapCount, hasHeapType, heapType)) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    if (hasHeapType && !IsQueryTypeCompatibleWithHeapType(type, heapType)) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    if (hasHeapCount && index >= heapCount) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), E_INVALIDARG, rawType, index);
        return;
    }
    auto* const side = GetOrCreateSideState(self);
    if (!side || !RetainQueryHeapDedup(side, nativeHeap.Get())) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), E_OUTOFMEMORY, rawType, index);
        return;
    }
    self->desktop->EndQuery(nativeHeap.Get(), type, index);
    if (type != D3D12_QUERY_TYPE_TIMESTAMP && side->openNativeQueries) --side->openNativeQueries;
    if (IsPipelineStatisticsQueryType(type) && side->openNativePipelineStatisticsQueries) {
        --side->openNativePipelineStatisticsQueries;
    }
    if (IsOcclusionQueryType(type)) {
        if (side && side->openNativeOcclusionQueries) --side->openNativeOcclusionQueries;
        g_queryPredCounters.endOcclusion.fetch_add(1ull, std::memory_order_relaxed);
    } else if (type == D3D12_QUERY_TYPE_TIMESTAMP) {
        g_queryPredCounters.endTimestamp.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_queryPredCounters.endOther.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void STDMETHODCALLTYPE VTableResolveQueryDataX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT startIndex,
    UINT numQueries, void* pDestinationBuffer, UINT64 alignedDestinationBufferOffset)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("ResolveQueryDataX", 0xF0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            rawType, startIndex, numQueries);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    if (numQueries == 0u) {
        return;
    }
    const auto rejectResolve = [&](HRESULT hr) noexcept {
        g_queryPredCounters.resolveSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        self->RecordFailure("ResolveQueryDataX", 0xF0, _ReturnAddress(), hr, rawType, startIndex, numQueries);
    };
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const UINT64 strideBytes = QueryTypeResultStrideBytes(type);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    auto* const rawDstRes = static_cast<ID3D12Resource*>(pDestinationBuffer);
    using Resource = pc_compat::ScarlettResource;
    auto* const dstProxy = Resource::TryFromResource(rawDstRes);
    const auto dstBinding = dstProxy ? dstProxy->AcquireNativeBufferBinding() :
        Resource::NativeBufferBinding{ComPtr<ID3D12Resource>(rawDstRes)};
    ID3D12Resource* const dstNative = dstBinding.native.Get();

    ComPtr<ID3D12QueryHeap> nativeHeap;
    bool hasHeapCount = false;
    UINT heapCount = 0u;
    bool hasHeapType = false;
    D3D12_QUERY_HEAP_TYPE heapType = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    const bool hasNativeHeap = TryAcquireQueryHeapCached(
        self, pQueryHeap, nativeHeap, hasHeapCount, heapCount, hasHeapType, heapType);
    if (!hasNativeHeap || !dstNative || strideBytes == 0ull ||
        !IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false) ||
        (alignedDestinationBufferOffset % 8ull) != 0ull ||
        numQueries > (UINT64_MAX / strideBytes)) {
        rejectResolve(E_INVALIDARG);
        return;
    }

    if (hasHeapType && !IsQueryTypeCompatibleWithHeapType(type, heapType)) {
        rejectResolve(E_INVALIDARG);
        return;
    }

    // Clamp the resolved range to the heap's recorded query count. The
    // destination capacity checks below keep operating on the clamped
    // byte count and still reject the whole remaining batch.
    UINT effectiveNumQueries = numQueries;
    if (hasHeapCount) {
        if (startIndex >= heapCount) {
            rejectResolve(E_INVALIDARG);
            return;
        }
        effectiveNumQueries = (std::min)(numQueries, heapCount - startIndex);
    }

    const UINT64 totalBytes = static_cast<UINT64>(effectiveNumQueries) * strideBytes;
    const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
    const UINT64 origin = dstBinding.origin.value_or(0ull);
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || origin > dstDesc.Width ||
        alignedDestinationBufferOffset > dstDesc.Width - origin) {
        rejectResolve(E_INVALIDARG);
        return;
    }
    const UINT64 nativeOffset = origin + alignedDestinationBufferOffset;
    D3D12_HEAP_PROPERTIES dstHeap{};
    if (nativeOffset % sizeof(UINT64) != 0ull ||
        totalBytes > dstDesc.Width - nativeOffset ||
        FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr))) {
        rejectResolve(E_INVALIDARG);
        return;
    }
    if (dstBinding.origin &&
        (alignedDestinationBufferOffset > dstBinding.logicalBytes ||
         totalBytes > dstBinding.logicalBytes - alignedDestinationBufferOffset)) {
        // Resolving past the title view must leave its neighboring native projections untouched.
        g_queryPredCounters.resolveSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    // C11: validation is complete and every rejection above recorded no
    // native query. Register the heap for keep-alive before any native
    // barrier flush or ResolveQueryData below, on both the direct and the
    // staged paths; a missing side state or allocation failure is a
    // visible rejection rather than a recorded query without retention.
    if (!RetainQueryHeapDedup(side, nativeHeap.Get())) {
        rejectResolve(E_OUTOFMEMORY);
        return;
    }

    FlushPendingBarriersIfAny(self);

    const auto stageResolve = [&](QueryResolveReadbackKind kind) noexcept {
        ComPtr<ID3D12Resource> stagingRb;
        UINT64 stagingOffset = 0ull;
        if (!TryStageQueryResolveReadback(
                self, side, rawDstRes, dstNative, alignedDestinationBufferOffset, totalBytes,
                kind, stagingRb, stagingOffset)) {
            return false;
        }
        self->desktop->ResolveQueryData(
            nativeHeap.Get(), type, startIndex, effectiveNumQueries, stagingRb.Get(), stagingOffset);
        if (!RetainTransferResourceDedup(*self, stagingRb.Get())) {
            return false;
        }
        return true;
    };

    const bool isUploadHeap =
        (dstHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
         dstHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD);
    if (!isUploadHeap) {
        CommonCopyBarrierContext barrierCtx{};
        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_DEST, side,
                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        if (barrierCtx.count > 0u) {
            CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, false, &barrierCtx);
        }
        self->desktop->ResolveQueryData(
            nativeHeap.Get(), type, startIndex, effectiveNumQueries,
            dstNative, nativeOffset);
        barrierCtx.Restore(self->desktop.Get());
        self->NotifyIndirectClampBarrierOrWrite(dstNative);
        if (!RetainTransferResourceDedup(*self, dstNative)) {
            rejectResolve(E_OUTOFMEMORY);
            return;
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            dstNative, nativeOffset, nativeOffset + totalBytes);
        if (dstProxy && dstProxy->ActiveCpuAddress()) {
            const bool needsPayloadCopy =
                dstHeap.Type == D3D12_HEAP_TYPE_DEFAULT || dstHeap.Type == D3D12_HEAP_TYPE_CUSTOM;
            if (needsPayloadCopy && side && side->predicationBuffer) {
                // ResolveQueryData is unpredicated. Clearing and rebinding for a CopyBufferRegion
                // would sample the title predicate again, possibly from the qword just resolved.
                if (!stageResolve(QueryResolveReadbackKind::NativeMirror)) {
                    rejectResolve(E_FAIL);
                }
            } else {
                TryQueueBufferCpuReadback(
                    self, side, rawDstRes, dstNative,
                    alignedDestinationBufferOffset, nativeOffset, totalBytes,
                    {.forceSmallDefault = true, .knownDstHeap = &dstHeap});
            }
        }
        g_queryPredCounters.resolveDirect.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    // Desktop D3D12 forbids ResolveQueryData directly into UPLOAD / GPU_UPLOAD heaps.
    // Stage through a READBACK slice (permanently COPY_DEST) and publish into title UMA RAM
    // on queue completion so CPU query reads never observe stale zeros.
    if (stageResolve(QueryResolveReadbackKind::UploadDestination)) {
        if (!RetainTransferResourceDedup(*self, dstNative)) {
            rejectResolve(E_OUTOFMEMORY);
        } else {
            g_queryPredCounters.resolveUploadStaged.fetch_add(1ull, std::memory_order_relaxed);
        }
    } else {
        g_queryPredCounters.resolveUploadNoCpu.fetch_add(1ull, std::memory_order_relaxed);
        rejectResolve(E_FAIL);
    }
}

void STDMETHODCALLTYPE VTableSetPredicationX(
    ScarlettCommandList* self, ID3D12Resource* pBuffer, UINT64 alignedBufferOffset,
    D3D12_PREDICATION_OP operation)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    void* const caller = _ReturnAddress();
    const auto recordFailure = [&](HRESULT hr) noexcept {
        self->RecordFailure("SetPredicationX", 0xF8, caller, hr,
                            alignedBufferOffset, static_cast<UINT>(operation));
    };
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    if (self->closed || !self->desktop ||
        (listType != D3D12_COMMAND_LIST_TYPE_DIRECT && listType != D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        recordFailure(DXGI_ERROR_INVALID_CALL);
        return;
    }

    const auto preparePredicationChange = [&]() {
        PrepareWorkAndMarkDirty(self, kDirtyTransfers);
        FlushPendingBarriersIfAny(self);
        // Both the clamp Dispatch and its consumers use the current latch.
        // Later jobs must never append to a clamp recorded under the old latch.
        if (self->indirectClampScratch) {
            self->indirectClampScratch->CloseLiveBatch();
        }
    };

    auto clearDesktopPredication = [&]() noexcept {
        if (auto* s = FindSideState(self)) {
            s->predicationBuffer = nullptr;
        }
        self->desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    };

    if (!pBuffer || !IsHardwarePredicationEnabled()) {
        preparePredicationChange();
        clearDesktopPredication();
        auto& counter = pBuffer ? g_queryPredCounters.predicationDisabledEnv : g_queryPredCounters.predicationClear;
        counter.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    if ((alignedBufferOffset % sizeof(UINT64)) != 0ull ||
        (operation != D3D12_PREDICATION_OP_EQUAL_ZERO &&
         operation != D3D12_PREDICATION_OP_NOT_EQUAL_ZERO)) {
        g_queryPredCounters.predicationSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        recordFailure(E_INVALIDARG);
        return;
    }

    using Resource = pc_compat::ScarlettResource;
    auto* const predProxy = Resource::TryFromResource(pBuffer);
    const auto binding = predProxy ? predProxy->AcquireNativeBufferBinding() :
        Resource::NativeBufferBinding{ComPtr<ID3D12Resource>(pBuffer)};
    ID3D12Resource* const nativeBuf = binding.native.Get();
    UINT64 nativeOffset = alignedBufferOffset;
    if (!nativeBuf || !binding.TranslateRange(nativeOffset, sizeof(UINT64)) ||
        nativeOffset % sizeof(UINT64) != 0ull) {
        g_queryPredCounters.predicationSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        recordFailure(E_INVALIDARG);
        return;
    }

    const D3D12_RESOURCE_DESC desc = nativeBuf->GetDesc();
    D3D12_HEAP_PROPERTIES predHeap{};
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        nativeOffset > desc.Width ||
        sizeof(UINT64) > desc.Width - nativeOffset ||
        FAILED(GetBufferBackingHeapProperties(*nativeBuf, &predHeap, nullptr))) {
        g_queryPredCounters.predicationSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        recordFailure(E_INVALIDARG);
        return;
    }

    // Never bind UPLOAD / GPU_UPLOAD / READBACK heaps to hardware SetPredication:
    // ResolveQueryData cannot target UPLOAD/GPU_UPLOAD directly on desktop D3D12,
    // so binding them would read stale zero predicates and false-cull real draws.
    if (predHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
        predHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
        predHeap.Type == D3D12_HEAP_TYPE_READBACK ||
        !CanTransitionCommonCopyResource(nativeBuf, side)) {
        g_queryPredCounters.predicationSkippedHeap.fetch_add(1ull, std::memory_order_relaxed);
        recordFailure(DXGI_ERROR_UNSUPPORTED);
        return;
    }

    // Validation is complete. Rejecting a new predicate must not clear or
    // resample the earlier latch, even if the caller already recorded work.
    preparePredicationChange();

    // Sync any CPU-written UMA predicate dword into DEFAULT/CUSTOM host buffer
    // (GpuWrittenResourceTracker preserves GPU-written query results automatically).
    if (predProxy && predProxy->ActiveCpuAddress()) {
        if (side && side->predicationBuffer != nullptr) {
            clearDesktopPredication();
        }
        ID3D12Device* dev = self->cachedDesktopDevice.Get();
        ComPtr<ID3D12Device> fetchedDev;
        if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
            dev = fetchedDev.Get();
        }
        if (dev) {
            const UINT64 cpuBase = static_cast<UINT64>(
                reinterpret_cast<UINT_PTR>(predProxy->ActiveCpuAddress()));
            if (alignedBufferOffset <= UINT64_MAX - cpuBase) {
                UmaBufferRefreshContext refreshCtx{};
                refreshCtx.device = dev;
                refreshCtx.cmdList = self->desktop.Get();
                refreshCtx.transferResources = &self->transferResources;
                refreshCtx.writableBufferOwnership = &self->writableBufferOwnership;
                refreshCtx.resourceRegistry = self->resourceRegistry.get();
                refreshCtx.listKey = self;
                refreshCtx.listIdentity = self->bindingIdentity;
                refreshCtx.listGeneration =
                    self->recordingGeneration ^ (self->cpuCopyMutationEpoch * 0x9E3779B97F4A7C15ull);
                refreshCtx.frameKey = self->activePassShared
                    ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                    : 0ull;
                refreshCtx.computeRecording = &self->computeRecording;
                refreshCtx.deferGpuCopyToPrologue = false;
                refreshCtx.deferSyncToSubmit = false;
                const auto res = RefreshRegisteredUmaBufferAtVa(
                    refreshCtx, nativeBuf, cpuBase + alignedBufferOffset, sizeof(UINT64),
                    binding.origin ? binding.token : 0ull);
                if (res.DidSync()) {
                    g_queryPredCounters.predicationUmaRefreshed.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
    }

    if (!RetainTransferResourceDedup(*self, nativeBuf)) {
        recordFailure(E_OUTOFMEMORY);
        return;
    }
    self->desktop->SetPredication(nativeBuf, nativeOffset, operation);
    if (side) {
        side->predicationBuffer = nativeBuf;
        side->predicationOffset = nativeOffset;
        side->predicationOp = operation;
    }
    g_queryPredCounters.predicationSet.fetch_add(1ull, std::memory_order_relaxed);
    if (operation == D3D12_PREDICATION_OP_EQUAL_ZERO) {
        g_queryPredCounters.predicationEqualZero.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_queryPredCounters.predicationNotEqualZero.fetch_add(1ull, std::memory_order_relaxed);
    }
}

bool FormatQueryPredicationTelemetryImpl(char* outBuf, size_t outBufBytes) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const auto load = [](const std::atomic<UINT64>& a) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(a.load(std::memory_order_relaxed));
    };
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "[pc_compat][query_predication] begin(occ=%llu other=%llu) end(occ=%llu ts=%llu other=%llu) "
        "resolve(direct=%llu uploadStaged=%llu uploadNoCpu=%llu skipInv=%llu) "
        "pred(set=%llu eq0=%llu ne0=%llu clr=%llu umaRef=%llu skipHeap=%llu skipInv=%llu disEnv=%llu)\n"
        "[pc_compat][barrier_x] bx=%llu(g=%llu t=%llu b=%llu glob=%llu tgt=%llu sN=%llu dRT=%llu "
        "gs=%llu/%llu/%llu/%llu al=%llu lay=%llu norm=%llu/%llu/%llu/%llu coal=%llu) rb=%llu(%llu/%llu) "
        "ff(s=%llu/%llu b=%llu/%llu v=%llu/%llu sc=%llu/%llu db=%llu/%llu)",
        load(g_queryPredCounters.beginOcclusion),
        load(g_queryPredCounters.beginOther),
        load(g_queryPredCounters.endOcclusion),
        load(g_queryPredCounters.endTimestamp),
        load(g_queryPredCounters.endOther),
        load(g_queryPredCounters.resolveDirect),
        load(g_queryPredCounters.resolveUploadStaged),
        load(g_queryPredCounters.resolveUploadNoCpu),
        load(g_queryPredCounters.resolveSkippedInvalid),
        load(g_queryPredCounters.predicationSet),
        load(g_queryPredCounters.predicationEqualZero),
        load(g_queryPredCounters.predicationNotEqualZero),
        load(g_queryPredCounters.predicationClear),
        load(g_queryPredCounters.predicationUmaRefreshed),
        load(g_queryPredCounters.predicationSkippedHeap),
        load(g_queryPredCounters.predicationSkippedInvalid),
        load(g_queryPredCounters.predicationDisabledEnv),
        load(g_barrierCounters.bxCalls),
        load(g_barrierCounters.bxGlobalItems),
        load(g_barrierCounters.bxTexItems),
        load(g_barrierCounters.bxBufItems),
        load(g_barrierCounters.bxGlobalUav),
        load(g_barrierCounters.bxTargetedUav),
        load(g_barrierCounters.bxSyncNoneSynced),
        load(g_barrierCounters.bxDropRtDsTex),
        load(g_barrierCounters.bxGlobFromGlobal),
        load(g_barrierCounters.bxGlobFromUnmatBuf),
        load(g_barrierCounters.bxGlobFromNonUavTex),
        load(g_barrierCounters.bxGlobFromNonUavBuf),
        load(g_barrierCounters.bxAliasedPool),
        load(g_barrierCounters.bxLegacyLayouts),
        load(g_barrierNormAtomics.widenedSyncNone),
        load(g_barrierNormAtomics.strippedExtraSyncAll),
        load(g_barrierNormAtomics.normalizedSplitBarriers),
        load(g_barrierNormAtomics.remappedDepthUavLayouts),
        load(g_barrierNormAtomics.coalescedBarriers),
        load(g_barrierCounters.rbCalls),
        load(g_barrierCounters.rbGlobalUav),
        load(g_barrierCounters.rbTargetedUav),
        load(g_fixedFunctionDedupAtomics.stencilDeduped),
        load(g_fixedFunctionDedupAtomics.stencilEmitted),
        load(g_fixedFunctionDedupAtomics.blendDeduped),
        load(g_fixedFunctionDedupAtomics.blendEmitted),
        load(g_fixedFunctionDedupAtomics.viewportDeduped),
        load(g_fixedFunctionDedupAtomics.viewportEmitted),
        load(g_fixedFunctionDedupAtomics.scissorDeduped),
        load(g_fixedFunctionDedupAtomics.scissorEmitted),
        load(g_fixedFunctionDedupAtomics.depthBoundsDeduped),
        load(g_fixedFunctionDedupAtomics.depthBoundsEmitted));
    if (n > 0 && IsPhaseProfileEnabledFast()) {
        const auto p04Prof = barrier_contract::SnapshotBarrierCoalesceProfile();
        const size_t used = (static_cast<size_t>(n) < outBufBytes)
            ? static_cast<size_t>(n)
            : (outBufBytes - 1u);
        if (used + 1u < outBufBytes) {
            static_cast<void>(std::snprintf(
                outBuf + used, outBufBytes - used,
                "\n[pc_compat][barrier_p04_prof] "
                "bx=%llu(in=%llu out=%llu coal=%llu p95=%u p99=%u max=%u cmp=%llu/%llu %.2fms) "
                "rb=%llu(in=%llu out=%llu p95=%u p99=%u max=%u cmp=%llu/%llu %.2fms)",
                static_cast<unsigned long long>(p04Prof.bxBatchCount),
                static_cast<unsigned long long>(p04Prof.bxInputBarriers),
                static_cast<unsigned long long>(p04Prof.bxOutputBarriers),
                static_cast<unsigned long long>(p04Prof.bxCoalesced),
                p04Prof.bxSizeP95,
                p04Prof.bxSizeP99,
                p04Prof.bxSizeMax,
                static_cast<unsigned long long>(p04Prof.bxComparisons),
                static_cast<unsigned long long>(p04Prof.bxMaxComparisons),
                p04Prof.bxSelfMs,
                static_cast<unsigned long long>(p04Prof.rbBatchCount),
                static_cast<unsigned long long>(p04Prof.rbInputBarriers),
                static_cast<unsigned long long>(p04Prof.rbOutputBarriers),
                p04Prof.rbSizeP95,
                p04Prof.rbSizeP99,
                p04Prof.rbSizeMax,
                static_cast<unsigned long long>(p04Prof.rbComparisons),
                static_cast<unsigned long long>(p04Prof.rbMaxComparisons),
                p04Prof.rbSelfMs));
        }
    }
    return n > 0;
}

void STDMETHODCALLTYPE VTableClearUnorderedAccessViewUintX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const UINT* values,
    UINT numRects,
    const D3D12_RECT* pRects)
{
    ClearUnorderedAccessViewImpl<false>(
        self, gpuHandle, cpuHandle, pResource, values, numRects, pRects,
        "ClearUnorderedAccessViewUintX", 0x1A8, _ReturnAddress());
    static std::atomic<UINT64> s_uavClearUintCount{0};
    UINT64 sample = 0;
    if (ShouldEmitHotDebugTrace() && ShouldSampleTrace(s_uavClearUintCount, sample) && values) {
        pc_compat::Trace("[pc_compat] ClearUnorderedAccessViewUintX 0x1A8 gpu=0x%llX cpu=0x%llX res=%p rects=%u (sample=%llu)",
                         static_cast<unsigned long long>(gpuHandle.ptr),
                         static_cast<unsigned long long>(cpuHandle.ptr),
                         pResource, numRects, static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE VTableWaitValue32X(
    ScarlettCommandList* self,
    UINT_PTR address,
    UINT comparison,
    UINT32 referenceValue,
    UINT32 maskValue,
    UINT flags)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (!self->poolView || self->closed) {
        self->RecordFailure("WaitValue32X", 0x248, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            address, comparison, flags);
        return;
    }
    const HRESULT hr = RecordValueWait(self, address, comparison, referenceValue, maskValue, flags, false);
    if (FAILED(hr)) {
        self->RecordFailure("WaitValue32X", 0x248, _ReturnAddress(), hr, address, comparison, flags);
        return;
    }
    cmdlist_telemetry::IncCompletions();
}

void STDMETHODCALLTYPE VTableClearUnorderedAccessViewFloatX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const FLOAT* values,
    UINT numRects,
    const D3D12_RECT* pRects)
{
    ClearUnorderedAccessViewImpl<true>(
        self, gpuHandle, cpuHandle, pResource, values, numRects, pRects,
        "ClearUnorderedAccessViewFloatX", 0x1B0, _ReturnAddress());
    static std::atomic<UINT64> s_uavClearFloatCount{0};
    UINT64 sample = 0;
    if (ShouldEmitHotDebugTrace() && ShouldSampleTrace(s_uavClearFloatCount, sample) && values) {
        pc_compat::Trace("[pc_compat] ClearUnorderedAccessViewFloatX 0x1B0 gpu=0x%llX cpu=0x%llX res=%p rects=%u (sample=%llu)",
                         static_cast<unsigned long long>(gpuHandle.ptr),
                         static_cast<unsigned long long>(cpuHandle.ptr),
                         pResource, numRects, static_cast<unsigned long long>(sample));
    }
}

void STDMETHODCALLTYPE VTableDiscardResourceX(
    ScarlettCommandList* self, ID3D12Resource* pResource, const D3D12_DISCARD_REGION* pRegion)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DiscardResourceX", 0x1B8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(pResource));
        return;
    }
    if (!pResource || !self->desktop) {
        return;
    }
    ComPtr<pc_compat::ScarlettResource> proxy = pc_compat::ScarlettResource::AcquireFromResource(pResource);
    ID3D12Resource* const unwrapped = proxy
        ? proxy->NativeResourceIfMaterialized()
        : pResource;
    if (!unwrapped) {
        return;
    }
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType =
        side ? GetCachedListTypeFromSide(self, *side) : GetCachedListType(self);
    if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        IsUploadOrReadbackHeapResource(unwrapped, side)) {
        return;
    }
    D3D12_RESOURCE_DESC desc{};
    if (!EnsureResourceDescCached(unwrapped, side, desc) ||
        desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return;
    }

    const auto states = self->textureStates.LookupStates(unwrapped);
    D3D12_DISCARD_REGION regionCopy{};
    std::array<D3D12_RECT, kStackClearRects> stackRects{};
    std::vector<D3D12_RECT> heapRects;
    const D3D12_DISCARD_REGION* regionArg = nullptr;
    if (pRegion) {
        if (!FastSehCopyCurrentProcessMemory(&regionCopy, pRegion, sizeof(regionCopy))) {
            return;
        }
        if (regionCopy.NumSubresources == 0u) {
            return;
        }
        // With multiple mips, adjacent subresource indices refer to differently
        // sized mips, even when the range crosses an array-slice or plane boundary.
        if (regionCopy.NumRects != 0u &&
            (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
             (desc.MipLevels > 1u && regionCopy.NumSubresources > 1u))) {
            return;
        }
        size_t totalSubs = states.subresources.size();
        if (totalSubs == 0u) {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* dev = self->cachedDesktopDevice.Get();
            if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
                dev = devHold.Get();
            }
            if (!dev) {
                return;
            }
            const UINT mips = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
            const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
                ? 1u
                : (desc.DepthOrArraySize > 0u ? static_cast<UINT>(desc.DepthOrArraySize) : 1u);
            const UINT planes = pc_compat::scarlett_format_policy_detail::QueryFormatPlaneCount(*dev, desc.Format);
            totalSubs = mips * slices * planes;
        }
        if (regionCopy.FirstSubresource >= totalSubs ||
            regionCopy.NumSubresources > totalSubs - regionCopy.FirstSubresource) {
            return;
        }
        const D3D12_RECT* rectPtr = nullptr;
        if (FAILED(CopyAndValidateClearRects(
                regionCopy.NumRects, regionCopy.pRects, stackRects, heapRects, rectPtr))) {
            return;
        }
        regionCopy.pRects = rectPtr;
        regionArg = &regionCopy;
    }

    const auto attachmentState = ResolveAliasedDiscardState(desc, listType, D3D12_BARRIER_LAYOUT_COMMON);
    const auto discardState = attachmentState == D3D12_RESOURCE_STATE_COMMON
        ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        : attachmentState;
    bool bracketFromCommon = false;
    if (!states.subresources.empty()) {
        // Desktop discard checks the selected mip/array/plane range. A mixed
        // texture must never fall through to an all-subresources COMMON barrier.
        if (!regionArg) {
            return;
        }
        const auto selected = states.subresources.subspan(regionArg->FirstSubresource, regionArg->NumSubresources);
        if (!std::all_of(selected.begin(), selected.end(),
                [discardState](auto state) { return state == discardState; })) {
            return;
        }
    } else if (states.uniform != discardState) {
        if (attachmentState == D3D12_RESOURCE_STATE_COMMON || self->textureStates.IsTracked(unwrapped)) {
            return;
        }
        const bool isAliasedPool = proxy
            ? proxy->IsAliasedPoolResource()
            : pc_compat::ScarlettResource::IsNativeAliasedPoolResource(unwrapped);
        if (!isAliasedPool || !HasClearRestoreCommonTag(unwrapped, side)) {
            return;
        }
        bracketFromCommon = true;
    }
    FlushPendingBarriersIfAny(self);
    if (!RetainTransferResourceDedup(*self, unwrapped)) {
        self->RecordFailure("DiscardResourceX", 0x1B8, _ReturnAddress(), E_OUTOFMEMORY,
                            TraceArgValue(pResource));
        return;
    }
    MarkListDirty(self, kDirtyTransfers | kDirtyNativeSegmentWork);
    self->hasUnrestoredDefaultWrite = true;
    auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
    if (aliases.HasActiveTwins() && aliases.MayBeTrackedSource(unwrapped)) {
        aliases.MarkSourceWritten(unwrapped);
    }
    if (!bracketFromCommon) {
        self->desktop->DiscardResource(unwrapped, regionArg);
        return;
    }
    D3D12_RESOURCE_BARRIER toDiscard{};
    toDiscard.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDiscard.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    toDiscard.Transition = {
        unwrapped,
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COMMON,
        discardState,
    };
    self->desktop->ResourceBarrier(1u, &toDiscard);
    // Leave the active latch intact while discarding aliased texture metadata.
    self->desktop->DiscardResource(unwrapped, regionArg);
    std::swap(toDiscard.Transition.StateBefore, toDiscard.Transition.StateAfter);
    self->desktop->ResourceBarrier(1u, &toDiscard);
}

void STDMETHODCALLTYPE VTableResourceBarrierX0x460(
    ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers,
    UINT sharedFlags, ScarlettResourceBarrierSummary* summaryActions)
{
    constexpr UINT kPreventPipelineSync = 0x00010000u;
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if ((sharedFlags & ~kPreventPipelineSync) != 0u) {
        self->RecordFailure("ResourceBarrierX", 0x460, _ReturnAddress(), E_NOTIMPL, numBarriers, sharedFlags);
        return;
    }
    ScarlettCommandList::ResourceBarrierX(self, numBarriers, barriers);
    if (summaryActions && SUCCEEDED(self->recordingStatus)) {
        // The legacy desktop path owns synchronization, including when the title
        // requests separate pipeline sync. No Xbox cache actions remain to replay.
        *summaryActions = {};
    }
}

} // namespace cmdlist_core_detail

void GetClearUavTelemetrySnapshot(
    UINT64& outUint, UINT64& outFloat, UINT64& outFloatRaw, UINT64& outSkipped) noexcept
{
    outUint = g_clearUavUintExecuted.load(std::memory_order_relaxed);
    outFloat = g_clearUavFloatExecuted.load(std::memory_order_relaxed);
    outFloatRaw = g_clearUavFloatAsRawUint.load(std::memory_order_relaxed);
    outSkipped = g_clearUavSkipped.load(std::memory_order_relaxed);
}

bool FormatQueryPredicationTelemetry(char* outBuf, size_t outBufBytes) noexcept
{
    return cmdlist_core_detail::FormatQueryPredicationTelemetryImpl(outBuf, outBufBytes);
}

namespace barrier_contract {

BarrierNormalizationStats SnapshotBarrierNormalizationTelemetry() noexcept
{
    BarrierNormalizationStats s{};
    s.widenedSyncNone = g_barrierNormAtomics.widenedSyncNone.load(std::memory_order_relaxed);
    s.strippedExtraSyncAll = g_barrierNormAtomics.strippedExtraSyncAll.load(std::memory_order_relaxed);
    s.normalizedSplitBarriers = g_barrierNormAtomics.normalizedSplitBarriers.load(std::memory_order_relaxed);
    s.remappedDepthUavLayouts = g_barrierNormAtomics.remappedDepthUavLayouts.load(std::memory_order_relaxed);
    s.coalescedBarriers = g_barrierNormAtomics.coalescedBarriers.load(std::memory_order_relaxed);
    s.externalPassAcquires = g_barrierNormAtomics.externalPassAcquires.load(std::memory_order_relaxed);
    s.externalPassRestores = g_barrierNormAtomics.externalPassRestores.load(std::memory_order_relaxed);
    return s;
}

BarrierCoalesceProfileStats SnapshotBarrierCoalesceProfile() noexcept
{
    BarrierCoalesceProfileStats s{};
    const UINT64 freq = QueryPerfFreqCached();
    const auto ticksToMs = [freq](UINT64 ticks) noexcept -> double {
        return (freq > 0ull && ticks > 0ull)
            ? (static_cast<double>(ticks) * 1000.0 / static_cast<double>(freq))
            : 0.0;
    };
    const auto computeHistogramPct = [](
        const std::array<UINT64, BarrierCoalesceProfileAtomics::kTotalBuckets>& hist,
        UINT64 total,
        UINT32 exactMax,
        UINT64 pct) noexcept -> UINT32 {
        if (total == 0ull) {
            return 0u;
        }
        const UINT64 target = (total * pct + 99ull) / 100ull;
        UINT64 running = 0ull;
        for (size_t i = 0u; i < hist.size(); ++i) {
            running += hist[i];
            if (running >= target) {
                return (std::min)(BarrierBucketUpperBound(i), exactMax);
            }
        }
        return exactMax;
    };

    s.rbBatchCount = g_barrierCoalesceProfRb.batchCount.load(std::memory_order_relaxed);
    s.rbInputBarriers = g_barrierCoalesceProfRb.totalInputBarriers.load(std::memory_order_relaxed);
    s.rbOutputBarriers = g_barrierCoalesceProfRb.totalOutputBarriers.load(std::memory_order_relaxed);
    s.rbComparisons = g_barrierCoalesceProfRb.totalComparisons.load(std::memory_order_relaxed);
    s.rbMaxComparisons = g_barrierCoalesceProfRb.maxComparisons.load(std::memory_order_relaxed);
    s.rbTicks = g_barrierCoalesceProfRb.totalTicks.load(std::memory_order_relaxed);
    s.rbSelfMs = ticksToMs(s.rbTicks);
    s.rbSizeMax = g_barrierCoalesceProfRb.maxBatchSize.load(std::memory_order_relaxed);

    s.bxBatchCount = g_barrierCoalesceProfBx.batchCount.load(std::memory_order_relaxed);
    s.bxInputBarriers = g_barrierCoalesceProfBx.totalInputBarriers.load(std::memory_order_relaxed);
    s.bxOutputBarriers = g_barrierCoalesceProfBx.totalOutputBarriers.load(std::memory_order_relaxed);
    s.bxCoalesced = g_barrierCoalesceProfBx.totalCoalesced.load(std::memory_order_relaxed);
    s.bxComparisons = g_barrierCoalesceProfBx.totalComparisons.load(std::memory_order_relaxed);
    s.bxMaxComparisons = g_barrierCoalesceProfBx.maxComparisons.load(std::memory_order_relaxed);
    s.bxTicks = g_barrierCoalesceProfBx.totalTicks.load(std::memory_order_relaxed);
    s.bxSelfMs = ticksToMs(s.bxTicks);
    s.bxSizeMax = g_barrierCoalesceProfBx.maxBatchSize.load(std::memory_order_relaxed);

    s.batchCount = s.rbBatchCount + s.bxBatchCount;
    s.totalInputBarriers = s.rbInputBarriers + s.bxInputBarriers;
    s.totalOutputBarriers = s.rbOutputBarriers + s.bxOutputBarriers;
    s.totalComparisons = s.rbComparisons + s.bxComparisons;
    s.maxComparisons = (std::max)(s.rbMaxComparisons, s.bxMaxComparisons);
    s.totalTicks = s.rbTicks + s.bxTicks;
    s.selfMs = ticksToMs(s.totalTicks);

    std::array<UINT64, BarrierCoalesceProfileAtomics::kTotalBuckets> histRb{};
    std::array<UINT64, BarrierCoalesceProfileAtomics::kTotalBuckets> histBx{};
    UINT64 totalRb = 0ull;
    UINT64 totalBx = 0ull;
    for (size_t i = 0u; i < histRb.size(); ++i) {
        histRb[i] = g_barrierCoalesceProfRb.sizeBuckets[i].load(std::memory_order_relaxed);
        histBx[i] = g_barrierCoalesceProfBx.sizeBuckets[i].load(std::memory_order_relaxed);
        totalRb += histRb[i];
        totalBx += histBx[i];
    }
    s.rbSizeP95 = computeHistogramPct(histRb, totalRb, s.rbSizeMax, 95ull);
    s.rbSizeP99 = computeHistogramPct(histRb, totalRb, s.rbSizeMax, 99ull);
    s.bxSizeP95 = computeHistogramPct(histBx, totalBx, s.bxSizeMax, 95ull);
    s.bxSizeP99 = computeHistogramPct(histBx, totalBx, s.bxSizeMax, 99ull);
    return s;
}

} // namespace barrier_contract

namespace fixed_function_state {

FixedFunctionDedupAtomics& GetFixedFunctionDedupAtomics() noexcept
{
    return g_fixedFunctionDedupAtomics;
}

FixedFunctionDedupStats SnapshotFixedFunctionDedupTelemetry() noexcept
{
    FixedFunctionDedupStats s{};
    s.stencilEmitted = g_fixedFunctionDedupAtomics.stencilEmitted.load(std::memory_order_relaxed);
    s.stencilDeduped = g_fixedFunctionDedupAtomics.stencilDeduped.load(std::memory_order_relaxed);
    s.blendEmitted = g_fixedFunctionDedupAtomics.blendEmitted.load(std::memory_order_relaxed);
    s.blendDeduped = g_fixedFunctionDedupAtomics.blendDeduped.load(std::memory_order_relaxed);
    s.viewportEmitted = g_fixedFunctionDedupAtomics.viewportEmitted.load(std::memory_order_relaxed);
    s.viewportDeduped = g_fixedFunctionDedupAtomics.viewportDeduped.load(std::memory_order_relaxed);
    s.scissorEmitted = g_fixedFunctionDedupAtomics.scissorEmitted.load(std::memory_order_relaxed);
    s.scissorDeduped = g_fixedFunctionDedupAtomics.scissorDeduped.load(std::memory_order_relaxed);
    s.depthBoundsEmitted = g_fixedFunctionDedupAtomics.depthBoundsEmitted.load(std::memory_order_relaxed);
    s.depthBoundsDeduped = g_fixedFunctionDedupAtomics.depthBoundsDeduped.load(std::memory_order_relaxed);
    s.depthBoundsList1CachedHits = g_fixedFunctionDedupAtomics.depthBoundsList1CachedHits.load(std::memory_order_relaxed);
    s.clobberInvalidations = g_fixedFunctionDedupAtomics.clobberInvalidations.load(std::memory_order_relaxed);
    return s;
}

} // namespace fixed_function_state

namespace cmdlist_barrier_state {

namespace {

constexpr bool IsLegacyWriteState(D3D12_RESOURCE_STATES state) noexcept
{
    constexpr uint32_t kLegacyWriteMask =
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_STREAM_OUT) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_DEST) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE) |
        static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);
    return (static_cast<uint32_t>(state) & kLegacyWriteMask) != 0u;
}

ID3D12Device* ResolveListDesktopDevice(
    ScarlettCommandList& list, ComPtr<ID3D12Device>& hold) noexcept
{
    if (list.cachedDesktopDevice) {
        return list.cachedDesktopDevice.Get();
    }
    if (list.desktop && SUCCEEDED(list.desktop->GetDevice(IID_PPV_ARGS(hold.GetAddressOf())))) {
        return hold.Get();
    }
    return nullptr;
}

} // namespace

ResourceHostStateQuery QueryResourceHostState(
    ScarlettCommandList& list,
    ID3D12Resource* resource,
    UINT subresource,
    D3D12_RESOURCE_STATES callerDeclaredState) noexcept
{
    ResourceHostStateQuery q{};
    q.state = callerDeclaredState;
    if (!resource) {
        return q;
    }
    ID3D12Resource* const native = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
    if (!native) {
        return q;
    }
    CommandListCoreSideState* const side = FindSideState(&list);
    const HeapTransitionClass heapClass = QueryHeapTransitionClassCached(native, side);
    if (heapClass == HeapTransitionClass::Upload) {
        q.state = D3D12_RESOURCE_STATE_GENERIC_READ;
        q.fixedHeapState = true;
        return q;
    }
    if (heapClass == HeapTransitionClass::Readback) {
        q.state = D3D12_RESOURCE_STATE_COPY_DEST;
        q.fixedHeapState = true;
        return q;
    }
    if (list.textureStates.IsTracked(native)) {
        q.trackedInTextureStates = true;
        q.hasMixedSubresourceStates = list.textureStates.HasMixedState(native);
        q.managedCommonRest = true;
        const auto view = list.textureStates.LookupStates(native);
        if (view.subresources.empty()) {
            q.state = view.uniform;
        } else if (subresource < view.subresources.size()) {
            q.state = view.subresources[subresource];
        } else {
            q.state = view.subresources[0];
        }
        return q;
    }
    D3D12_RESOURCE_STATES statefulState = D3D12_RESOURCE_STATE_COMMON;
    bool splitInFlight = false;
    bool statefulMixed = false;
    if (CmdListBarrierSideRegistry::Instance().QueryStateful(
            list, native, subresource, statefulState, splitInFlight, statefulMixed)) {
        q.state = statefulState;
        q.trackedStatefulTransition = true;
        q.splitTransitionInFlight = splitInFlight;
        q.hasMixedSubresourceStates = statefulMixed;
        return q;
    }
    if (IsBufferResourceCached(native, side) || HasClearRestoreCommonTag(native, side)) {
        q.state = D3D12_RESOURCE_STATE_COMMON;
        q.managedCommonRest = true;
        return q;
    }
    q.state = callerDeclaredState;
    return q;
}

HRESULT TransitionResourceForExternalPass(
    ScarlettCommandList& list,
    const ExternalPassResourceRequest& request,
    ExternalPassResourceSnapshot& outSnapshot) noexcept
{
    outSnapshot = {};
    if (!list.desktop || list.closed || !request.resource) {
        return E_INVALIDARG;
    }
    ID3D12Resource* const native = pc_compat::ScarlettResource::Unwrap(request.resource);
    if (!native) {
        return E_INVALIDARG;
    }

    FlushPendingBarriersIfAny(&list);
    CommandListCoreSideState* const side = GetOrCreateSideState(&list);
    const D3D12_COMMAND_LIST_TYPE listType =
        side ? GetCachedListTypeFromSide(&list, *side) : GetCachedListType(&list);

    outSnapshot.nativeResource = native;
    outSnapshot.subresource = request.subresource;
    outSnapshot.isWrite = request.isWrite;

    const HeapTransitionClass heapClass = QueryHeapTransitionClassCached(native, side);
    if (heapClass == HeapTransitionClass::Upload) {
        if (request.isWrite || IsLegacyWriteState(request.requiredState)) {
            return E_INVALIDARG;
        }
        outSnapshot.skippedFixedHeap = true;
        outSnapshot.uniformStateBefore = D3D12_RESOURCE_STATE_GENERIC_READ;
        outSnapshot.stateDuring = D3D12_RESOURCE_STATE_GENERIC_READ;
        return S_OK;
    }
    if (heapClass == HeapTransitionClass::Readback) {
        if (request.requiredState != D3D12_RESOURCE_STATE_COPY_DEST &&
            request.requiredState != D3D12_RESOURCE_STATE_COMMON) {
            return E_INVALIDARG;
        }
        outSnapshot.skippedFixedHeap = true;
        outSnapshot.uniformStateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        outSnapshot.stateDuring = D3D12_RESOURCE_STATE_COPY_DEST;
        return S_OK;
    }

    D3D12_RESOURCE_DESC desc{};
    if (!EnsureResourceDescCached(native, side, desc)) {
        return E_INVALIDARG;
    }
    const bool isBuffer = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool isDepth = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const bool allowsRt = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool allowsUav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    const bool denySrv = (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0;

    if (((request.requiredState & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 && !allowsUav) ||
        ((request.requiredState & D3D12_RESOURCE_STATE_RENDER_TARGET) != 0 && !allowsRt) ||
        ((request.requiredState & (D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_DEPTH_READ)) != 0 && !isDepth) ||
        ((request.requiredState & (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) != 0 && denySrv)) {
        return E_INVALIDARG;
    }

    D3D12_RESOURCE_STATES targetState = SanitizeDesktopResourceStates(request.requiredState, listType);
    targetState = barrier_contract::SanitizeLegacyStateForResourceFlags(targetState, isDepth, allowsUav);
    if (request.requiredState != D3D12_RESOURCE_STATE_COMMON && targetState == D3D12_RESOURCE_STATE_COMMON) {
        // Requested state is unsupported on this command list type (e.g. PIXEL_SHADER_RESOURCE on COMPUTE).
        return E_INVALIDARG;
    }

    if (!RetainTransferResourceDedup(list, native)) {
        return E_OUTOFMEMORY;
    }
    MarkListDirty(&list, kDirtyTransfers);

    const bool useTextureTracker =
        !isBuffer && (list.textureStates.IsTracked(native) || HasClearRestoreCommonTag(native, side));
    if (useTextureTracker) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* const device = ResolveListDesktopDevice(list, devHold);
        if (!device) {
            return E_POINTER;
        }
        outSnapshot.usedTextureStatesTracker = true;
        outSnapshot.wasTrackedInTextureStates = list.textureStates.IsTracked(native);
        const auto view = list.textureStates.LookupStates(native);
        if (!view.subresources.empty()) {
            outSnapshot.hadMixedSubresources = true;
            try {
                outSnapshot.savedSubresourceStates.assign(view.subresources.begin(), view.subresources.end());
            } catch (const std::bad_alloc&) {
                return E_OUTOFMEMORY;
            }
            outSnapshot.uniformStateBefore = view.uniform;
        } else {
            outSnapshot.uniformStateBefore = outSnapshot.wasTrackedInTextureStates
                ? view.uniform
                : D3D12_RESOURCE_STATE_COMMON;
        }
        outSnapshot.stateDuring = targetState;
        const HRESULT hr = list.textureStates.Ensure(
            *list.desktop.Get(), *device, *native, request.subresource, targetState,
            D3D12_RESOURCE_STATE_COMMON);
        if (FAILED(hr)) {
            return hr;
        }
        return S_OK;
    }

    D3D12_RESOURCE_STATES stateBefore = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES trackedState = D3D12_RESOURCE_STATE_COMMON;
    bool trackedSplit = false;
    bool trackedMixed = false;
    if (CmdListBarrierSideRegistry::Instance().QueryStateful(
            list, native, request.subresource, trackedState, trackedSplit, trackedMixed)) {
        // Fail closed rather than emitting an illegal FLAG_NONE transition across
        // an in-flight BEGIN_ONLY split barrier or mixed per-subresource stateful states.
        if (trackedSplit ||
            (request.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && trackedMixed)) {
            return E_INVALIDARG;
        }
        stateBefore = trackedState;
        outSnapshot.hadStatefulTrackerEntry = true;
        outSnapshot.statefulPriorState = trackedState;
    } else if (isBuffer) {
        stateBefore = D3D12_RESOURCE_STATE_COMMON;
    } else {
        stateBefore = barrier_contract::SanitizeLegacyStateForResourceFlags(
            SanitizeDesktopResourceStates(request.callerDeclaredState, listType),
            isDepth, allowsUav);
    }

    outSnapshot.uniformStateBefore = stateBefore;
    outSnapshot.stateDuring = targetState;
    if (stateBefore != targetState) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition = {native, request.subresource, stateBefore, targetState};
        list.desktop->ResourceBarrier(1u, &barrier);
        NoteStatefulResourceTransition(
            list, native, request.subresource, targetState, D3D12_RESOURCE_BARRIER_FLAG_NONE);
    }
    return S_OK;
}

HRESULT BeginExternalPassResources(
    ScarlettCommandList& list,
    std::span<const ExternalPassResourceRequest> requests,
    ExternalPassStateScope& outScope) noexcept
{
    outScope = {};
    if (!list.desktop || list.closed) {
        return E_INVALIDARG;
    }
    std::vector<ExternalPassResourceRequest> deduped;
    try {
        deduped.reserve(requests.size());
        for (const auto& req : requests) {
            if (!req.resource) {
                continue;
            }
            ID3D12Resource* const native = pc_compat::ScarlettResource::Unwrap(req.resource);
            if (!native) {
                return E_INVALIDARG;
            }
            // Validate against EVERY overlapping entry in `deduped` before mutating so
            // widening a per-subresource entry to ALL_SUBRESOURCES cannot bypass a
            // conflict with a later sibling subresource entry.
            size_t firstMatchIdx = SIZE_MAX;
            D3D12_RESOURCE_STATES mergedState = req.requiredState;
            UINT mergedSubresource = req.subresource;
            bool mergedIsWrite = req.isWrite;
            for (size_t idx = 0u; idx < deduped.size(); ++idx) {
                const auto& existing = deduped[idx];
                if (existing.resource != native ||
                    !barrier_contract::SubresourcesOverlap(existing.subresource, mergedSubresource)) {
                    continue;
                }
                if (existing.subresource == mergedSubresource) {
                    if (existing.requiredState == mergedState) {
                        mergedIsWrite = mergedIsWrite || existing.isWrite;
                    } else if (!existing.isWrite && !mergedIsWrite &&
                               !IsLegacyWriteState(existing.requiredState) &&
                               !IsLegacyWriteState(mergedState)) {
                        mergedState = static_cast<D3D12_RESOURCE_STATES>(
                            static_cast<uint32_t>(existing.requiredState) |
                            static_cast<uint32_t>(mergedState));
                    } else {
                        return E_INVALIDARG;
                    }
                } else {
                    if (existing.requiredState != mergedState) {
                        return E_INVALIDARG;
                    }
                    mergedSubresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    mergedIsWrite = mergedIsWrite || existing.isWrite;
                }
                if (firstMatchIdx == SIZE_MAX) {
                    firstMatchIdx = idx;
                }
            }
            if (firstMatchIdx != SIZE_MAX) {
                deduped[firstMatchIdx].subresource = mergedSubresource;
                deduped[firstMatchIdx].requiredState = mergedState;
                deduped[firstMatchIdx].isWrite = mergedIsWrite;
                for (size_t idx = deduped.size(); idx > firstMatchIdx + 1u; --idx) {
                    const auto& other = deduped[idx - 1u];
                    if (other.resource == native &&
                        barrier_contract::SubresourcesOverlap(other.subresource, mergedSubresource)) {
                        deduped.erase(deduped.begin() + static_cast<ptrdiff_t>(idx - 1u));
                    }
                }
            } else {
                ExternalPassResourceRequest resolved = req;
                resolved.resource = native;
                deduped.push_back(resolved);
            }
        }
        outScope.resources.reserve(deduped.size());
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }

    outScope.owner = &list;
    outScope.recordingGeneration = list.recordingGeneration;
    outScope.nativeList = list.desktop.Get();
    outScope.active = true;

    const auto rollbackScope = [&]() noexcept {
        for (auto& s : outScope.resources) {
            s.isWrite = false;
        }
        if (outScope.active && outScope.owner &&
            list.recordingGeneration == outScope.recordingGeneration &&
            list.desktop.Get() == outScope.nativeList &&
            !list.closed) {
            for (size_t i = outScope.resources.size(); i > 0u; --i) {
                static_cast<void>(RestoreResourceAfterExternalPass(list, outScope.resources[i - 1u]));
            }
        }
        outScope.active = false;
        outScope.resources.clear();
        outScope.owner = nullptr;
        outScope.nativeList = nullptr;
    };

    for (const auto& req : deduped) {
        ExternalPassResourceSnapshot snap{};
        const HRESULT hr = TransitionResourceForExternalPass(list, req, snap);
        if (FAILED(hr)) {
            rollbackScope();
            return hr;
        }
        try {
            outScope.resources.push_back(std::move(snap));
        } catch (const std::bad_alloc&) {
            snap.isWrite = false;
            static_cast<void>(RestoreResourceAfterExternalPass(list, snap));
            rollbackScope();
            return E_OUTOFMEMORY;
        }
    }
    g_barrierNormAtomics.externalPassAcquires.fetch_add(1ull, std::memory_order_relaxed);
    return S_OK;
}

HRESULT RestoreResourceAfterExternalPass(
    ScarlettCommandList& list,
    ExternalPassResourceSnapshot& snapshot) noexcept
{
    if (!list.desktop || list.closed || !snapshot.nativeResource) {
        return E_INVALIDARG;
    }
    if (snapshot.skippedFixedHeap) {
        return S_OK;
    }
    FlushPendingBarriersIfAny(&list);
    CommandListCoreSideState* const side = GetOrCreateSideState(&list);
    const D3D12_COMMAND_LIST_TYPE listType =
        side ? GetCachedListTypeFromSide(&list, *side) : GetCachedListType(&list);
    const bool allowsUav = ResourceAllowsUavCached(snapshot.nativeResource, side);

    // Emit a deterministic trailing UAV barrier whenever a written pass resource
    // does not undergo an out-of-UAV transition during restore (for example, when
    // stateBefore == stateDuring == UNORDERED_ACCESS or COMMON, or when mixed
    // subresources remain in UNORDERED_ACCESS).
    if (snapshot.isWrite && listType != D3D12_COMMAND_LIST_TYPE_COPY) {
        bool staysInSameState =
            !snapshot.hadMixedSubresources &&
            snapshot.stateDuring == snapshot.uniformStateBefore;
        bool mixedStaysUav = false;
        if (snapshot.hadMixedSubresources &&
            snapshot.stateDuring == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            for (const auto s : snapshot.savedSubresourceStates) {
                if (s == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    mixedStaysUav = true;
                    break;
                }
            }
        }
        if (staysInSameState || mixedStaysUav) {
            D3D12_RESOURCE_BARRIER uavDone{};
            uavDone.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavDone.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            uavDone.UAV.pResource = allowsUav ? snapshot.nativeResource : nullptr;
            list.desktop->ResourceBarrier(1u, &uavDone);
        }
    }

    HRESULT hr = S_OK;
    if (snapshot.usedTextureStatesTracker) {
        ComPtr<ID3D12Device> devHold;
        ID3D12Device* const device = ResolveListDesktopDevice(list, devHold);
        if (!device) {
            return E_POINTER;
        }
        if (snapshot.hadMixedSubresources && !snapshot.savedSubresourceStates.empty()) {
            const size_t subCount = snapshot.savedSubresourceStates.size();
            if (subCount <= 16u) {
                std::array<CommandListTextureStates::StateRequest, 16u> stackReqs{};
                for (size_t sub = 0u; sub < subCount; ++sub) {
                    stackReqs[sub] = CommandListTextureStates::StateRequest{
                        snapshot.nativeResource,
                        static_cast<UINT>(sub),
                        snapshot.savedSubresourceStates[sub],
                        D3D12_RESOURCE_STATE_COMMON};
                }
                hr = list.textureStates.EnsureBatch(
                    *list.desktop.Get(), *device, std::span(stackReqs).first(subCount));
            } else {
                std::vector<CommandListTextureStates::StateRequest> restoreReqs;
                try {
                    restoreReqs.reserve(subCount);
                    for (UINT sub = 0u; sub < static_cast<UINT>(subCount); ++sub) {
                        restoreReqs.push_back(CommandListTextureStates::StateRequest{
                            snapshot.nativeResource,
                            sub,
                            snapshot.savedSubresourceStates[sub],
                            D3D12_RESOURCE_STATE_COMMON});
                    }
                } catch (const std::bad_alloc&) {
                    return E_OUTOFMEMORY;
                }
                hr = list.textureStates.EnsureBatch(*list.desktop.Get(), *device, restoreReqs);
            }
        } else if (!snapshot.wasTrackedInTextureStates &&
                   snapshot.uniformStateBefore == D3D12_RESOURCE_STATE_COMMON) {
            list.textureStates.RestoreResource(*list.desktop.Get(), snapshot.nativeResource);
        } else {
            hr = list.textureStates.Ensure(
                *list.desktop.Get(), *device, *snapshot.nativeResource,
                snapshot.subresource, snapshot.uniformStateBefore, D3D12_RESOURCE_STATE_COMMON);
        }
    } else {
        if (snapshot.stateDuring != snapshot.uniformStateBefore) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition = {
                snapshot.nativeResource,
                snapshot.subresource,
                snapshot.stateDuring,
                snapshot.uniformStateBefore};
            list.desktop->ResourceBarrier(1u, &barrier);
        }
        if (snapshot.hadStatefulTrackerEntry) {
            NoteStatefulResourceTransition(
                list,
                snapshot.nativeResource,
                snapshot.subresource,
                snapshot.statefulPriorState,
                D3D12_RESOURCE_BARRIER_FLAG_NONE);
        } else {
            CmdListBarrierSideRegistry::Instance().EraseStateful(
                list, snapshot.nativeResource, snapshot.subresource);
        }
    }

    if (snapshot.isWrite) {
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            snapshot.nativeResource, 0ull, UINT64_MAX);
        if (list.titleListType != D3D12_COMMAND_LIST_TYPE_COPY &&
            !IsBufferResourceCached(snapshot.nativeResource, side)) {
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                list.mappedTexReadbackWrites, snapshot.nativeResource);
        }
        auto& aliases = pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance();
        if (aliases.HasActiveTwins() && aliases.MayBeTrackedSource(snapshot.nativeResource)) {
            aliases.MarkSourceWritten(snapshot.nativeResource);
        }
        list.NotifyIndirectClampBarrierOrWrite(snapshot.nativeResource);
    }
    return hr;
}

HRESULT EndExternalPassResources(ExternalPassStateScope& scope) noexcept
{
    if (!scope.active || !scope.owner) {
        scope.active = false;
        scope.resources.clear();
        return S_OK;
    }
    ScarlettCommandList& list = *scope.owner;
    HRESULT firstError = S_OK;
    const bool listMatchesLiveRecording =
        list.recordingGeneration == scope.recordingGeneration &&
        list.desktop.Get() == scope.nativeList &&
        !list.closed;
    if (listMatchesLiveRecording) {
        for (size_t i = scope.resources.size(); i > 0u; --i) {
            const HRESULT hr = RestoreResourceAfterExternalPass(list, scope.resources[i - 1u]);
            if (FAILED(hr) && SUCCEEDED(firstError)) {
                firstError = hr;
            }
        }
    } else if (!scope.resources.empty()) {
        // Active resources could not be restored because the list was closed, reset,
        // or rotated mid-scope: fail closed rather than silently reporting S_OK.
        firstError = DXGI_ERROR_INVALID_CALL;
    }
    if (FAILED(firstError) && listMatchesLiveRecording) {
        list.RecordFailure(
            "EndExternalPassResources", 0u, _ReturnAddress(), firstError,
            static_cast<UINT64>(scope.resources.size()));
    }
    NotifyNativeFixedFunctionStateClobbered(list);
    list.desktopGfxCache.InvalidateAll();
    list.computeRecording.InvalidateDesktopPipeline();
    list.activeDesktopGraphicsRoot = nullptr;
    list.desktopGraphicsRootClobbered = true;
    scope.active = false;
    scope.resources.clear();
    scope.owner = nullptr;
    scope.nativeList = nullptr;
    if (SUCCEEDED(firstError)) {
        g_barrierNormAtomics.externalPassRestores.fetch_add(1ull, std::memory_order_relaxed);
    }
    return firstError;
}

void NotifyNativeFixedFunctionStateClobbered(ScarlettCommandList& list) noexcept
{
    list.desktopGfxCache.viewportValid = false;
    list.desktopGfxCache.scissorValid = false;
    list.desktopGfxCache.stencilValid = false;
    list.desktopGfxCache.blendFactorValid = false;
    list.desktopGfxCache.depthBoundsValid = false;
    list.desktopGfxCache.topologyValid = false;
    static_cast<void>(CmdListBarrierSideRegistry::Instance().BumpClobberEpoch(list));
    g_fixedFunctionDedupAtomics.clobberInvalidations.fetch_add(1ull, std::memory_order_relaxed);
}

UINT64 QueryFixedFunctionClobberEpoch(const ScarlettCommandList& list) noexcept
{
    return CmdListBarrierSideRegistry::Instance().QueryClobberEpoch(list);
}

void ResetStatefulResourceTracking(const ScarlettCommandList& list) noexcept
{
    CmdListBarrierSideRegistry::Instance().ResetStateful(list);
}

void NoteStatefulResourceTransition(
    const ScarlettCommandList& list,
    ID3D12Resource* nativeResource,
    UINT subresource,
    D3D12_RESOURCE_STATES stateAfter,
    D3D12_RESOURCE_BARRIER_FLAGS flags) noexcept
{
    CmdListBarrierSideRegistry::Instance().NoteTransition(
        list, nativeResource, subresource, stateAfter, flags);
}

} // namespace cmdlist_barrier_state

} // namespace pc_compat::d3d12_internal
