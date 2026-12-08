// Command-list barrier translation, query/timestamp/frame-value recording,
// and render-target, depth-stencil, UAV clear, shading-rate, and discard recording.

#include "cmdlist_core_internal.h"
#include "../gpu_pass_profiler.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../scarlett_gpu_written_tracker.h"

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
    const bool alreadyRetained = IsRecentlyRetainedResource(self->transferResources, unwrapped);
    if (alreadyRetained && (trustRecentRetainedDevice || resEntry != nullptr)) {
        if (resEntry) {
            resEntry->retainedInTransfer = true;
        }
        resource = unwrapped;
        return BarrierTranslateStatus::Keep;
    }
    if (!resEntry) {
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
    if (!alreadyRetained) {
        try {
            self->transferResources.emplace_back(unwrapped);
        } catch (const std::bad_alloc&) {
            outHr = E_OUTOFMEMORY;
            return BarrierTranslateStatus::Error;
        }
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
    const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !unwrapped) {
        return false;
    }
    // In TranslatedOnlyMode, keep DEFAULT/CUSTOM buffers in COMMON (relying on
    // D3D12 implicit promotion + ExecuteCommandLists decay + UAV ordering) and
    // let the command-list tracker manage temporary states of tagged textures
    // independently of the title's transitions.
    if (IsBufferResourceCached(unwrapped, side)) {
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

bool ResourceAllowsUavCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->hasDesc) {
        return (meta->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    if (meta) {
        meta->desc = desc;
        meta->hasDesc = true;
        meta->isBuffer = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
    }
    return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
}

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
    if (!self || !pc_compat::MappedTextureReadbackHub::HasEnrolledTextures()) {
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
    D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!unwrapped || IsUploadOrReadbackHeapResource(unwrapped, side)) {
        return TransitionBarrierAction::Skip;
    }
    const D3D12_RESOURCE_STATES rawBefore = barrier.Transition.StateBefore;
    const D3D12_RESOURCE_STATES rawAfter = barrier.Transition.StateAfter;
    if (rawBefore == rawAfter) {
        return TransitionBarrierAction::Skip;
    }
    barrier.Flags = SanitizeDesktopBarrierFlags(barrier.Type, barrier.Flags);
    if (ShouldConvertLegacyTransitionForCommonInvariant(side, unwrapped, barrier)) {
        const bool isBuf = IsBufferResourceCached(unwrapped, side);
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY ||
            !NeedsUavBarrierForCommonInvariantTransition(isBuf, rawBefore, rawAfter)) {
            return TransitionBarrierAction::Skip;
        }
        if (ResourceAllowsUavCached(unwrapped, side)) {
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
    const D3D12_RESOURCE_STATES sanBefore = SanitizeDesktopResourceStates(rawBefore, listType);
    const D3D12_RESOURCE_STATES sanAfter = SanitizeDesktopResourceStates(rawAfter, listType);
    barrier.Transition.StateBefore = sanBefore;
    barrier.Transition.StateAfter = sanAfter;
    if (sanBefore == sanAfter) {
        if ((sanAfter & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) != 0 &&
            listType != D3D12_COMMAND_LIST_TYPE_COPY &&
            ResourceAllowsUavCached(unwrapped, side)) {
            return TransitionBarrierAction::ConvertToTargetedUav;
        }
        return TransitionBarrierAction::Skip;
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
    const size_t beforeRetained = self->transferResources.size();
    const auto rollback = [&](HRESULT hr) noexcept {
        self->transferResources.resize(beforeRetained);
        if (side) {
            side->ClearPerResetCaches();
        }
        self->RecordFailure("ResourceBarrierX", 0xD0, caller, hr, numBarriers);
    };

    constexpr size_t kStackBarrierCap = 32u;
    D3D12_RESOURCE_BARRIER stackTranslated[kStackBarrierCap];
    std::vector<D3D12_RESOURCE_BARRIER> heapTranslated;
    D3D12_RESOURCE_BARRIER* outBuf = stackTranslated;
    if (numBarriers > kStackBarrierCap) {
        try {
            heapTranslated.resize(numBarriers);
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
    size_t syntheticGlobalUavIndex = SIZE_MAX;
    std::array<ID3D12Resource*, kStackBarrierCap> convertedGlobalResources{};
    size_t convertedGlobalCount = 0u;
    bool convertedGlobalOverflow = false;

    for (UINT i = 0u; i < numBarriers; ++i) {
        D3D12_RESOURCE_BARRIER barrier = barriers[i];
        const size_t beforeItem = self->transferResources.size();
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
            self->transferResources.resize(beforeItem);
            continue;
        }
        InvalidateAliasSourceForBarrier(barrier);
        NoteMappedTextureReadbackBarrierWrite(self, barrier);
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const TransitionBarrierAction action =
                ClassifyAndSanitizeTransitionBarrier(side, barrier.Transition.pResource, listType, barrier);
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
                    syntheticGlobalUavIndex = outCount;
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
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            if (barrier.UAV.pResource != nullptr &&
                IsUploadOrReadbackHeapResource(barrier.UAV.pResource, side)) {
                continue;
            }
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        }
        outBuf[outCount++] = barrier;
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
    if (side) {
        for (size_t i = 0u; i < outCount; ++i) {
            PrepareNativeBarrier(*self, outBuf[i]);
            EnqueueNativeBarrier(self, *side, outBuf[i], i != syntheticGlobalUavIndex);
        }
    } else {
        // The side-state allocation failed. Flush at each boundary so a
        // direct restore never overtakes an earlier translated barrier.
        for (size_t i = 0u; i < outCount; ++i) {
            const auto& b = outBuf[i];
            PrepareNativeBarrier(*self, b);
            if (i != syntheticGlobalUavIndex) {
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

HRESULT RecordFrameValue64(ScarlettCommandList* self, UINT_PTR address, UINT64 value,
                           bool& usedDeferredCpuFallback)
{
    bool skipNativeFrameWrites = false;
    bool resolvedWritableKnown = false;
    bool resolvedIsWritable = false;
    const UINT64 resolvedAliasAddr = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    if (self->hasFrameWrites) {
        skipNativeFrameWrites = self->frameWrites.IsCpuFallback();
    } else {
        SIZE_T regionSize = 0u;
        bool isXmemUma = false;
        resolvedWritableKnown = true;
        resolvedIsWritable = FastQueryWritableCompletionQword(resolvedAliasAddr, &regionSize, &isXmemUma);
        if (!resolvedIsWritable || isXmemUma || regionSize > static_cast<SIZE_T>(4u) * 1024u * 1024u) {
            skipNativeFrameWrites = true;
        }
    }
    HRESULT hr = skipNativeFrameWrites ? DXGI_ERROR_UNSUPPORTED : self->PrepareFrameWrites(address);
    if (SUCCEEDED(hr)) {
        if (self->frameWrites.IsCpuFallback()) {
            hr = DXGI_ERROR_UNSUPPORTED;
        } else {
            FlushPendingBarriersIfAny(self);
            hr = self->frameWrites.RecordWrite64(self->desktop.Get(), address, value, self->frameMarkerUploads);
            if (SUCCEEDED(hr) && !self->frameMarkerUploads.empty()) {
                MarkListDirty(self, kDirtyFrameWrites);
            }
        }
    }
    if (FAILED(hr)) {
        const UINT64 resolved = resolvedAliasAddr
            ? resolvedAliasAddr
            : pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
        const bool writable = resolvedWritableKnown ? resolvedIsWritable : IsWritableCompletionQword(resolved);
        if (writable) {
            try {
                self->deferredCompletionWrites.emplace_back(resolved, value);
                MarkListDirty(self, kDirtyFrameWrites);
                usedDeferredCpuFallback = true;
                hr = S_OK;
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            }
        } else {
            hr = E_INVALIDARG;
        }
    }
    return hr;
}

HRESULT RecordValueWait(ScarlettCommandList* self, UINT_PTR address, UINT comparison,
                        UINT64 reference, UINT64 mask, UINT flags, bool is64Bit) noexcept
{
    // GDKX WAIT_FLAGS selects an engine; desktop queue ordering is conservative.
    if (comparison < D3D12_COMPARISON_FUNC_NEVER || comparison > D3D12_COMPARISON_FUNC_ALWAYS)
        return E_INVALIDARG;
    if ((flags & ~3u) != 0u) return E_NOTIMPL;
    if (comparison == D3D12_COMPARISON_FUNC_ALWAYS) return S_OK;
    const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    if (!resolved || resolved % (is64Bit ? sizeof(UINT64) : sizeof(UINT32)) != 0)
        return E_INVALIDARG;
    auto* side = GetOrCreateSideState(self);
    if (!side) return E_OUTOFMEMORY;
    if (!side->recordedValueWrites.empty() && self->desktop) {
        // Never hoist a wait ahead of an earlier value write on the same list:
        // trapping the producer write behind its own consumer wait deadlocks
        // cross-queue handoffs (e.g. Direct -> AsyncCompute -> Direct).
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

constexpr UINT kMaxClearRects = 4096u;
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
    if (!rects || rectCount > kMaxClearRects) {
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

    const bool suspendPred = (side.predicationBuffer != nullptr);
    if (suspendPred) {
        self->desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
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
    if (suspendPred) {
        self->desktop->SetPredication(
            side.predicationBuffer, side.predicationOffset, side.predicationOp);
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

void RetainQueryHeapDedup(
    CommandListCoreSideState* side, ID3D12QueryHeap* heap) noexcept
{
    if (!side || !heap) {
        return;
    }
    for (const auto& existing : side->retainedQueryHeaps) {
        if (existing.Get() == heap) {
            return;
        }
    }
    try {
        side->retainedQueryHeaps.emplace_back(heap);
    } catch (const std::bad_alloc&) {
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
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SINT:
        return true;
    default:
        return false;
    }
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
    if (self->closed) {
        self->RecordFailure(opName, vtableSlot, callerAddr, DXGI_ERROR_INVALID_CALL, numRects);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType = side
        ? GetCachedListTypeFromSide(self, *side)
        : GetCachedListType(self);
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY || !self->desktop || !self->descriptors) {
        return;
    }
    using ValueT = std::conditional_t<IsFloat, FLOAT, UINT>;
    std::array<ValueT, 4> clearVals{};
    if (!values || !FastSehCopyCurrentProcessMemory(clearVals.data(), values, sizeof(clearVals))) {
        return;
    }
    std::array<D3D12_RECT, kStackClearRects> stackRects{};
    std::vector<D3D12_RECT> heapRects;
    const D3D12_RECT* rectPtr = nullptr;
    const HRESULT rectHr = CopyAndValidateClearRects(numRects, pRects, stackRects, heapRects, rectPtr);
    if (FAILED(rectHr)) {
        if (rectHr == E_OUTOFMEMORY) {
            self->RecordFailure(opName, vtableSlot, callerAddr, E_OUTOFMEMORY, numRects);
        }
        return;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE nativeGpu{};
    ID3D12DescriptorHeap* visibleHeap = nullptr;
    D3D12_DESCRIPTOR_HEAP_TYPE heapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease> lease;
    const HRESULT gpuHr = self->descriptors->ResolveGpuTableForTranslated(
        gpuHandle.ptr, 1u, nativeGpu, &visibleHeap, nullptr, &heapType, &lease,
        /*requireFullSpan=*/true, /*requireCbvSnapshot=*/false);
    if (FAILED(gpuHr) || !visibleHeap || nativeGpu.ptr == 0ull ||
        heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    pc_compat::ScarlettDescriptorBridge::UavShadowEntry shadowEntry{};
    if (lease && !lease->UavShadows().empty()) {
        shadowEntry = lease->UavShadows()[0];
    } else {
        std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> shadowScratch;
        if (self->descriptors->CollectUavShadowsForGpuRange(nativeGpu, 1u, shadowScratch) > 0u &&
            !shadowScratch.empty()) {
            shadowEntry = shadowScratch[0];
        } else if (gpuHandle.ptr != nativeGpu.ptr &&
                   self->descriptors->CollectUavShadowsForGpuRange(gpuHandle, 1u, shadowScratch) > 0u &&
                   !shadowScratch.empty()) {
            shadowEntry = shadowScratch[0];
        }
    }

    bool isShadow = false;
    ID3D12Resource* targetRes = nullptr;
    ID3D12Resource* const unwrappedTitleRes = pResource ? pc_compat::ScarlettResource::Unwrap(pResource) : nullptr;
    if (shadowEntry.shadowResource) {
        if (shadowEntry.readOnly) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
        isShadow = true;
        targetRes = shadowEntry.shadowResource.Get();
        if (shadowEntry.sourceNativeResource) {
            RetainTransferResourceDedup(self->transferResources, shadowEntry.sourceNativeResource.Get());
        }
    } else {
        targetRes = unwrappedTitleRes;
    }
    if (!targetRes || IsUploadOrReadbackHeapResource(targetRes, side) ||
        !ResourceAllowsUavCached(targetRes, side)) {
        g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    const D3D12_RESOURCE_DESC targetDesc = targetRes->GetDesc();
    const bool targetIsBuffer = (targetDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (targetIsBuffer && numRects > 0u) {
        for (UINT i = 0u; i < numRects; ++i) {
            if (rectPtr[i].top != 0 || rectPtr[i].bottom != 1) {
                g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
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
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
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
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
    }

    bool inspectedRawBufferUav = false;
    DXGI_FORMAT inspectedBufferUavFormat = DXGI_FORMAT_UNKNOWN;
    if (!isShadow && targetIsBuffer && self->descriptors->CpuCopyMirrorEnabled()) {
        using Bridge = pc_compat::ScarlettDescriptorBridge;
        Bridge::CpuMirrorToken tok{};
        bool hasTok = false;
        const UINT64 candidateAddrs[2]{
            gpuHandle.ptr,
            static_cast<UINT64>(cpuHandle.ptr)
        };
        for (const UINT64 addr : candidateAddrs) {
            if (addr < 0x10000ull) {
                continue;
            }
            Bridge::CpuMirrorToken probe{};
            if (FastSehCopyCurrentProcessMemory(
                    &probe, reinterpret_cast<const void*>(static_cast<UINT_PTR>(addr)), sizeof(probe)) &&
                probe.magic == Bridge::kCpuMirrorTokenMagic) {
                tok = probe;
                hasTok = true;
                break;
            }
        }
        if (hasTok) {
            Bridge::CpuMirrorToken effectiveTok = tok;
            if (Bridge::IsPendingRawToken(tok)) {
                Bridge::CpuMirrorToken resolvedTok{};
                if (self->descriptors->ResolvePendingRawTokenForExternal(tok, resolvedTok)) {
                    effectiveTok = resolvedTok;
                }
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            ComPtr<ID3D12Resource> inspectedRes;
            self->descriptors->InspectCpuMirrorUav(effectiveTok, uavDesc, inspectedRes);
            if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                if ((uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0 ||
                    uavDesc.Format == DXGI_FORMAT_R32_TYPELESS) {
                    inspectedRawBufferUav = true;
                } else if (uavDesc.Buffer.StructureByteStride == 0u &&
                           uavDesc.Format != DXGI_FORMAT_UNKNOWN) {
                    inspectedBufferUavFormat = uavDesc.Format;
                }
            }
        }
    }

    const bool isRawBufferUav =
        inspectedRawBufferUav ||
        (isShadow && targetIsBuffer &&
         (shadowEntry.shadowFormat == DXGI_FORMAT_R32_TYPELESS || shadowEntry.shadowFormat == DXGI_FORMAT_UNKNOWN));

    DXGI_FORMAT effectiveFormat = DXGI_FORMAT_UNKNOWN;
    if (isShadow && shadowEntry.shadowFormat != DXGI_FORMAT_UNKNOWN) {
        effectiveFormat = shadowEntry.shadowFormat;
    } else if (isRawBufferUav) {
        effectiveFormat = DXGI_FORMAT_R32_TYPELESS;
    } else if (inspectedBufferUavFormat != DXGI_FORMAT_UNKNOWN) {
        effectiveFormat = inspectedBufferUavFormat;
    } else {
        effectiveFormat = targetDesc.Format;
    }

    bool emitAsRawUintBits = false;
    const bool typelessTexClear =
        !targetIsBuffer && IsTypelessUavClearCompatibleFormat(effectiveFormat);
    if constexpr (IsFloat) {
        if (isRawBufferUav) {
            // Desktop D3D12 rejects ClearUnorderedAccessViewFloat on R32_TYPELESS RAW buffers;
            // emit ClearUnorderedAccessViewUint with the raw IEEE-754 float bit patterns instead.
            emitAsRawUintBits = true;
        } else if (effectiveFormat == DXGI_FORMAT_UNKNOWN) {
            // Unverified buffer UAV in translated mode: skip to avoid GPU fault on raw/structured views.
            if (targetIsBuffer) {
                g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
                return;
            }
        } else if (!typelessTexClear && !IsFloatClearCompatibleFormat(effectiveFormat)) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
            return;
        }
    } else {
        if (effectiveFormat != DXGI_FORMAT_UNKNOWN &&
            !typelessTexClear &&
            !IsUintClearCompatibleFormat(effectiveFormat, isRawBufferUav)) {
            g_clearUavSkipped.fetch_add(1ull, std::memory_order_relaxed);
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
            self->PrepareDynamicTableLeases();
            self->dynamicTableLeases.emplace_back(lease);
        }
    } catch (const std::bad_alloc&) {
        self->RecordFailure(opName, vtableSlot, callerAddr, E_OUTOFMEMORY, numRects);
        return;
    }
    RetainTransferResourceDedup(self->transferResources, targetRes);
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
    if (isShadow) {
        const bool canShadowSync = shadowEntry.sourceNativeResource != nullptr;
        if (canShadowSync) {
            if (shadowEntry.isDepthStencil) self->RestoreTextureStates();
            else RestoreTrackedTexture(*self, shadowEntry.sourceNativeResource.Get());
            bool clobbered = false;
            const bool synced = self->descriptors->RecordUavShadowPreSync(
                self->desktop.Get(), shadowEntry, D3D12_RESOURCE_STATE_COMMON,
                targetIsBuffer ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                &self->transferResources, &clobbered);
            if (clobbered) {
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
            if (!synced && shadowEntry.isDepthStencil) {
                if (tempBoundHeaps) {
                    if (prevCount > 0u) {
                        self->desktop->SetDescriptorHeaps(prevCount, prevHeaps.data());
                    }
                    self->desktopGraphicsRootClobbered = true;
                    self->desktopGfxCache.InvalidateHeapsAndRoot();
                    self->computeRecording.InvalidateDesktopPipeline();
                }
                self->RecordFailure(opName, vtableSlot, callerAddr, DXGI_ERROR_UNSUPPORTED, numRects);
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
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &self->transferResources, &clobbered);
            shadowCopiedBack = copiedBack;
            if (clobbered) {
                self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
            }
            if (!copiedBack && shadowEntry.isDepthStencil) {
                self->RecordFailure(opName, vtableSlot, callerAddr, DXGI_ERROR_UNSUPPORTED, numRects);
            }
        }
        if (targetIsBuffer) {
            D3D12_RESOURCE_BARRIER toCommon{};
            toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCommon.Transition = {
                targetRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON};
            self->desktop->ResourceBarrier(1u, &toCommon);
        }
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(targetRes, 0ull, UINT64_MAX);
        if (!targetIsBuffer) {
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                self->mappedTexReadbackWrites, targetRes);
        }
        if (shadowCopiedBack && shadowEntry.sourceNativeResource) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                shadowEntry.sourceNativeResource.Get(), 0ull, UINT64_MAX);
            if (!targetIsBuffer) {
                pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                    self->mappedTexReadbackWrites, shadowEntry.sourceNativeResource.Get());
            }
        }
        if (shadowCopiedBack && unwrappedTitleRes && unwrappedTitleRes != targetRes &&
            unwrappedTitleRes != shadowEntry.sourceNativeResource.Get()) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                unwrappedTitleRes, 0ull, UINT64_MAX);
            if (!targetIsBuffer) {
                pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                    self->mappedTexReadbackWrites, unwrappedTitleRes);
            }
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
                self->RecordFailure(opName, vtableSlot, callerAddr, hr);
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
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(targetRes, 0ull, UINT64_MAX);
        if (!targetIsBuffer) {
            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                self->mappedTexReadbackWrites, targetRes);
        }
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

HRESULT ScarlettCommandList::PrepareFrameWrites(UINT_PTR address)
{
    if (!address || !poolView || closed) {
        return DXGI_ERROR_INVALID_CALL;
    }
    if (hasFrameWrites) {
        return S_OK;
    }
    MEMORY_BASIC_INFORMATION region{};
    if (!VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region))) {
        return E_INVALIDARG;
    }
    ComPtr<ID3D12Device> device;
    ID3D12Device* devPtr = cachedDesktopDevice.Get();
    if (!devPtr) {
        const HRESULT hr = desktop->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
        devPtr = device.Get();
    }
    const HRESULT opened = frameWrites.Open(devPtr, region.AllocationBase);
    hasFrameWrites = SUCCEEDED(opened);
    return opened;
}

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
    const UINT64 resolved = pc_compat::TranslateScarlettUmaAlias(static_cast<UINT64>(address));
    const UINT64 alignedQword = resolved & ~7ull;
    bool skipNative = false;
    bool writableKnown = false;
    bool isWritable = false;
    if (self->hasFrameWrites) {
        skipNative = self->frameWrites.IsCpuFallback();
    } else {
        SIZE_T regionSize = 0u;
        bool isXmemUma = false;
        writableKnown = true;
        isWritable = (resolved != 0ull && (resolved % sizeof(UINT32)) == 0ull) &&
                     FastQueryWritableCompletionQword(alignedQword, &regionSize, &isXmemUma);
        if (!isWritable || isXmemUma || regionSize > static_cast<SIZE_T>(4u) * 1024u * 1024u) {
            skipNative = true;
        }
    }
    HRESULT hr = skipNative ? DXGI_ERROR_UNSUPPORTED : self->PrepareFrameWrites(address);
    bool needsDeferredPublish = false;
    if (SUCCEEDED(hr)) {
        if (self->frameWrites.IsCpuFallback()) {
            hr = DXGI_ERROR_UNSUPPORTED;
        } else {
            FlushPendingBarriersIfAny(self);
            hr = self->frameWrites.RecordWrite(self->desktop.Get(), address, value);
            if (SUCCEEDED(hr)) {
                MarkListDirty(self, kDirtyFrameWrites);
            }
        }
    }
    if (FAILED(hr)) {
        const bool writable = writableKnown
            ? isWritable
            : (resolved != 0ull && (resolved % sizeof(UINT32)) == 0ull &&
               IsWritableCompletionQword(alignedQword));
        if (writable) {
            needsDeferredPublish = true;
            MarkListDirty(self, kDirtyFrameWrites);
            hr = S_OK;
        } else {
            hr = E_INVALIDARG;
        }
    }
    if (SUCCEEDED(hr) && resolved != 0ull) {
        if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
            try {
                side->recordedValueWrites.push_back(
                    ScarlettRecordedValueWrite{resolved, static_cast<UINT64>(value), false, needsDeferredPublish});
            } catch (const std::bad_alloc&) {
                hr = E_OUTOFMEMORY;
            }
        }
    }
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
            hr = RecordFrameValue64(self, address, word1, deferred);
            if (SUCCEEDED(hr)) {
                resolved = pc_compat::TranslateScarlettUmaAlias(address);
                if (resolved != 0ull) {
                    if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
                        try {
                            side->recordedValueWrites.push_back(
                                ScarlettRecordedValueWrite{resolved, word1, true, deferred});
                        } catch (const std::bad_alloc&) {
                            hr = E_OUTOFMEMORY;
                        }
                    }
                }
            }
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
            UINT masked = static_cast<UINT>(flags) & allowedClear;
            if ((view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_DEPTH) != 0) {
                masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_DEPTH);
            }
            if (!hasStencil || (view.dsvFlags & D3D12_DSV_FLAG_READ_ONLY_STENCIL) != 0) {
                masked &= ~static_cast<UINT>(D3D12_CLEAR_FLAG_STENCIL);
            }
            const D3D12_CLEAR_FLAGS effectiveFlags = static_cast<D3D12_CLEAR_FLAGS>(masked);
            if (effectiveFlags == 0) {
                return S_OK;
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
                ID3D12GraphicsCommandList5* list5Ptr = nullptr;
                ComPtr<ID3D12GraphicsCommandList5> tempList5;
                if (side) {
                    if (!side->queriedList5) {
                        side->queriedList5 = true;
                        hr = self->desktop.As(&side->list5);
                    } else {
                        hr = side->list5 ? S_OK : E_NOINTERFACE;
                    }
                    list5Ptr = side->list5.Get();
                } else {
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
                    const TransitionBarrierAction action =
                        ClassifyAndSanitizeTransitionBarrier(side, unwrapped, listType, b);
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

    constexpr uint32_t kWriteAccessMask =
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_STREAM_OUTPUT) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);
    constexpr uint32_t kTextureWriteAccessMask =
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RENDER_TARGET) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
        static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);
    auto isWriteAccess = [](D3D12_BARRIER_ACCESS access) noexcept -> bool {
        return access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
               (static_cast<uint32_t>(access) & kWriteAccessMask) != 0u;
    };
    auto isTextureWriteAccess = [](D3D12_BARRIER_ACCESS access) noexcept -> bool {
        return access != D3D12_BARRIER_ACCESS_NO_ACCESS &&
               (static_cast<uint32_t>(access) & kTextureWriteAccessMask) != 0u;
    };
    auto isWriteLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        switch (desktopLayout) {
        case D3D12_BARRIER_LAYOUT_RENDER_TARGET:
        case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE:
        case D3D12_BARRIER_LAYOUT_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
        case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
            return true;
        default:
            return false;
        }
    };
    auto isUavOrCopyLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        switch (desktopLayout) {
        case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_UNORDERED_ACCESS:
        case D3D12_BARRIER_LAYOUT_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST:
        case D3D12_BARRIER_LAYOUT_RESOLVE_DEST:
        case D3D12_BARRIER_LAYOUT_VIDEO_DECODE_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_PROCESS_WRITE:
        case D3D12_BARRIER_LAYOUT_VIDEO_ENCODE_WRITE:
            return true;
        default:
            return false;
        }
    };
    auto isCommonLayout = [](D3D12_BARRIER_LAYOUT desktopLayout) noexcept -> bool {
        switch (desktopLayout) {
        case D3D12_BARRIER_LAYOUT_COMMON:
        case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON:
        case D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COMMON:
            return true;
        default:
            return false;
        }
    };
    auto isBeginSplit = [](D3D12_BARRIER_SYNC syncAfter) noexcept -> bool {
        return syncAfter == D3D12_BARRIER_SYNC_SPLIT;
    };
    auto isEndSplit = [](D3D12_BARRIER_SYNC syncBefore, D3D12_BARRIER_SYNC syncAfter) noexcept -> bool {
        return syncBefore == D3D12_BARRIER_SYNC_SPLIT &&
               syncAfter != D3D12_BARRIER_SYNC_NONE &&
               syncAfter != D3D12_BARRIER_SYNC_SPLIT;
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
                        if (gb.SyncBefore == D3D12_BARRIER_SYNC_NONE || isBeginSplit(gb.SyncAfter)) {
                            continue;
                        }
                        const bool endSplit = isEndSplit(gb.SyncBefore, gb.SyncAfter);
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = true;
                        } else if (gb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            // Keep write-release synchronization across batched ExecuteCommandLists
                            // (where the next list's SyncBefore==NONE acquire is skipped).
                            needsSync = isWriteAccess(gb.AccessBefore) ||
                                        gb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            const bool commonGlobal =
                                gb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                                gb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                gb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                gb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            const bool indirectAfter =
                                gb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                ((static_cast<uint32_t>(gb.AccessAfter) &
                                  static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                            needsSync = isWriteAccess(gb.AccessBefore) || isWriteAccess(gb.AccessAfter) ||
                                        commonGlobal || execOnly || indirectAfter;
                        }
                        if (needsSync) {
                            needGlobalUav = true;
                            needGlobalAliasing = true;
                            globReasonGlobal = true;
                            needUnknownIndirectClampInvalidation = true;
                            if (endSplit || isTextureWriteAccess(gb.AccessBefore) ||
                                gb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON) {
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
                        // Normalize Xbox tail layouts (30/31/32) before classifying write/common state.
                        const D3D12_BARRIER_LAYOUT layoutBefore =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutBefore);
                        const D3D12_BARRIER_LAYOUT layoutAfter =
                            pc_compat::TranslateScarlettBarrierLayoutToDesktop(tb.LayoutAfter);
                        const bool endSplit = isEndSplit(tb.SyncBefore, tb.SyncAfter);
                        const bool priorWrite =
                            tb.SyncBefore != D3D12_BARRIER_SYNC_NONE &&
                            (isWriteAccess(tb.AccessBefore) || isWriteLayout(layoutBefore));
                        const bool aliasPriorWrite =
                            priorWrite ||
                            (tb.SyncBefore != D3D12_BARRIER_SYNC_NONE &&
                             (tb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                              (endSplit && isCommonLayout(layoutBefore))));
                        const bool aliasEntryTrigger =
                            (layoutBefore == D3D12_BARRIER_LAYOUT_UNDEFINED ||
                             (static_cast<UINT>(tb.Flags) &
                              static_cast<UINT>(D3D12_TEXTURE_BARRIER_FLAG_DISCARD)) != 0u) &&
                            layoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED;
                        ComPtr<pc_compat::ScarlettResource> proxy;
                        ID3D12Resource* unwrapped = nullptr;
                        bool isAliasedPool = false;
                        if (tb.pResource) {
                            proxy = pc_compat::ScarlettResource::AcquireFromResource(tb.pResource);
                            if (proxy) {
                                unwrapped = proxy->NativeResourceIfMaterialized();
                                if (!unwrapped && aliasEntryTrigger && !isBeginSplit(tb.SyncAfter) &&
                                    listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                                    proxy->IsAliasedPoolCandidate()) {
                                    unwrapped = proxy->EnsureNative();
                                }
                                isAliasedPool = proxy->IsAliasedPoolResource();
                            } else {
                                unwrapped = tb.pResource;
                                if (aliasEntryTrigger && !isBeginSplit(tb.SyncAfter) &&
                                    listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                                    isAliasedPool =
                                        pc_compat::ScarlettResource::IsNativeAliasedPoolResource(unwrapped);
                                }
                            }
                        }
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
                        if (priorWrite || isWriteAccess(tb.AccessAfter) || isWriteLayout(layoutAfter)) {
                            pc_compat::MappedTextureReadbackHub::NoteCandidateWrite(
                                self->mappedTexReadbackWrites, unwrapped);
                        }
                        const bool hasCommonTag = HasClearRestoreCommonTag(unwrapped, side);
                        if (isAliasedPool && aliasEntryTrigger && !isBeginSplit(tb.SyncAfter) &&
                            listType != D3D12_COMMAND_LIST_TYPE_COPY) {
                            flushFallbackOrdering();
                            RetainTransferResourceDedup(self->transferResources, unwrapped);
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
                        // stateful textures, use legacy transitions so their layout stays in
                        // the same tracking model as creation and the rest of the command list.
                        if (listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                            layoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                            layoutAfter != D3D12_BARRIER_LAYOUT_UNDEFINED &&
                            !hasCommonTag) {
                            const auto rawBefore = BarrierLayoutToLegacyResourceState(tb.LayoutBefore);
                            const auto rawAfter = BarrierLayoutToLegacyResourceState(tb.LayoutAfter);
                            const auto before = SanitizeDesktopResourceStates(rawBefore, listType);
                            const auto after = SanitizeDesktopResourceStates(rawAfter, listType);
                            const bool supported =
                                (before != D3D12_RESOURCE_STATE_COMMON || rawBefore == before) &&
                                (after != D3D12_RESOURCE_STATE_COMMON || rawAfter == after);
                            if (supported && before != after) {
                                const auto flags = isBeginSplit(tb.SyncAfter)
                                    ? D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY
                                    : (isEndSplit(tb.SyncBefore, tb.SyncAfter) ? D3D12_RESOURCE_BARRIER_FLAG_END_ONLY
                                                                               : D3D12_RESOURCE_BARRIER_FLAG_NONE);
                                flushFallbackOrdering();
                                RestoreTrackedTexture(*self, unwrapped);
                                RetainTransferResourceDedup(self->transferResources, unwrapped);
                                MarkListDirty(self, kDirtyTransfers);
                                const HRESULT hr = RecordLegacyTextureLayoutBarrier(self, *side, tb, unwrapped, before, after, flags);
                                if (FAILED(hr)) {
                                    self->RecordFailure("BarrierX", 0x490, _ReturnAddress(), hr, numBarrierGroups);
                                    return;
                                }
                                // Match ResourceBarrierX: a forwarded title transition leaves the
                                // managed COMMON path, so this list cannot join the read-only batch.
                                self->hasUnrestoredDefaultWrite = true;
                                ++legacyLayouts;
                                continue;
                            }
                        }
                        if (tb.SyncBefore == D3D12_BARRIER_SYNC_NONE || isBeginSplit(tb.SyncAfter)) {
                            continue;
                        }
                        const bool commonTex =
                            tb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                            tb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                        const bool execOnly =
                            tb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            tb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = isWriteLayout(layoutBefore) || isCommonLayout(layoutBefore) ||
                                        isWriteAccess(tb.AccessAfter) || isWriteLayout(layoutAfter) ||
                                        tb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                        } else if (tb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = priorWrite || tb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            needsSync = isWriteAccess(tb.AccessBefore) || isWriteAccess(tb.AccessAfter) ||
                                        isWriteLayout(layoutBefore) || isWriteLayout(layoutAfter) ||
                                        commonTex || execOnly;
                        }
                        if (!needsSync) {
                            continue;
                        }
                        if (needGlobalUav || listType == D3D12_COMMAND_LIST_TYPE_COPY) {
                            continue;
                        }
                        if (ResourceAllowsUavCached(unwrapped, side)) {
                            if (hasCommonTag && !endSplit && !execOnly && !commonTex) {
                                constexpr uint32_t kTexUavOrCopyOrderMask =
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_DECODE_WRITE) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_PROCESS_WRITE) |
                                    static_cast<uint32_t>(D3D12_BARRIER_ACCESS_VIDEO_ENCODE_WRITE);
                                const bool accessNeedsUav =
                                    (tb.AccessBefore != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                     (static_cast<uint32_t>(tb.AccessBefore) & kTexUavOrCopyOrderMask) != 0u) ||
                                    (tb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                     (static_cast<uint32_t>(tb.AccessAfter) & kTexUavOrCopyOrderMask) != 0u);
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
                            RetainTransferResourceDedup(self->transferResources, unwrapped);
                            retainedAnyTransfer = true;
                            D3D12_RESOURCE_BARRIER uavBarrier{};
                            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                            uavBarrier.UAV.pResource = unwrapped;
                            PrepareNativeBarrier(*self, uavBarrier);
                            EnqueueNativeBarrier(self, *side, uavBarrier, /*notifyIndirectClamp=*/false);
                            ++targetedUavEmitted;
                        } else {
                            // Managed non-UAV textures (RTV/DSV/MSAA/BC/sRGB) already have explicit
                            // COMMON <-> RTV/DSV transitions via textureStates; only emit a global
                            // barrier when a prior COPY_DEST or shadowed UAV write must be ordered.
                            constexpr uint32_t kNonUavTexOrderMask =
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_COPY_DEST) |
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_UNORDERED_ACCESS) |
                                static_cast<uint32_t>(D3D12_BARRIER_ACCESS_RESOLVE_DEST);
                            const bool needsGlobalForNonUavTex =
                                (tb.AccessBefore != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                 (static_cast<uint32_t>(tb.AccessBefore) & kNonUavTexOrderMask) != 0u) ||
                                layoutBefore == D3D12_BARRIER_LAYOUT_COPY_DEST ||
                                layoutBefore == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COPY_DEST ||
                                layoutBefore == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_COPY_DEST ||
                                layoutBefore == D3D12_BARRIER_LAYOUT_RESOLVE_DEST ||
                                layoutBefore == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
                            if (needsGlobalForNonUavTex) {
                                needGlobalUav = true;
                                globReasonNonUavTex = true;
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
                        if (isBeginSplit(bb.SyncAfter)) {
                            continue;
                        }
                        const bool aliasBufEntryTrigger =
                            bb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            (bb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS ||
                             bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                             bb.SyncBefore == D3D12_BARRIER_SYNC_NONE);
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
                                RetainTransferResourceDedup(self->transferResources, unwrapped);
                                retainedAnyTransfer = true;
                                MarkListDirty(self, kDirtyTransfers);
                                RecordAliasedPoolBufferActivationBarrier(self, *side, unwrapped);
                                ++aliasedPoolBarriers;
                                continue;
                            }
                        }
                        if (bb.SyncBefore == D3D12_BARRIER_SYNC_NONE) {
                            continue;
                        }
                        const bool endSplit = isEndSplit(bb.SyncBefore, bb.SyncAfter);
                        const bool indirectAfter =
                            bb.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS &&
                            ((static_cast<uint32_t>(bb.AccessAfter) &
                              static_cast<uint32_t>(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT)) != 0u);
                        bool needsSync = false;
                        if (endSplit) {
                            needsSync = true;
                        } else if (bb.SyncAfter == D3D12_BARRIER_SYNC_NONE) {
                            needsSync = isWriteAccess(bb.AccessBefore) ||
                                        bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                            if (needsSync) {
                                ++syncAfterNoneSynced;
                            }
                        } else {
                            const bool commonBuf =
                                bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON ||
                                bb.AccessAfter == D3D12_BARRIER_ACCESS_COMMON;
                            const bool execOnly =
                                bb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS &&
                                bb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS;
                            needsSync = isWriteAccess(bb.AccessBefore) || isWriteAccess(bb.AccessAfter) ||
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
                            continue;
                        }
                        if (!ResourceAllowsUavCached(unwrapped, side)) {
                            // Non-UAV buffer cannot be written as native UAV; only escalate to
                            // global ordering when a prior write (COPY_DEST / shadowed UAV / COMMON)
                            // or split-barrier end may have produced data.
                            const bool priorBufWrite =
                                endSplit ||
                                isWriteAccess(bb.AccessBefore) ||
                                bb.AccessBefore == D3D12_BARRIER_ACCESS_COMMON;
                            if (priorBufWrite) {
                                needGlobalUav = true;
                                globReasonNonUavBuf = true;
                            }
                            continue;
                        }
                        RetainTransferResourceDedup(self->transferResources, unwrapped);
                        retainedAnyTransfer = true;
                        D3D12_RESOURCE_BARRIER uavBarrier{};
                        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                        uavBarrier.UAV.pResource = unwrapped;
                        EnqueueNativeBarrier(self, *side, uavBarrier, /*notifyIndirectClamp=*/false);
                        ++targetedUavEmitted;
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

bool TryStageUploadQueryResolveReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes,
    ComPtr<ID3D12Resource>& outStagingRb,
    UINT64& outStagingOffset) noexcept;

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
    if (TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap)) {
        if (IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/true)) {
            self->desktop->BeginQuery(nativeHeap.Get(), type, index);
            auto* side = GetOrCreateSideState(self);
            if (side) ++side->openNativeQueries;
            RetainQueryHeapDedup(side, nativeHeap.Get());
            if (IsOcclusionQueryType(type)) {
                g_queryPredCounters.beginOcclusion.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_queryPredCounters.beginOther.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        return;
    }
}

void STDMETHODCALLTYPE VTableEndQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("EndQueryX", 0xE8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, rawType, index);
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const auto type = static_cast<D3D12_QUERY_TYPE>(rawType);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    ComPtr<ID3D12QueryHeap> nativeHeap;
    if (TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap)) {
        if (IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false)) {
            self->desktop->EndQuery(nativeHeap.Get(), type, index);
            auto* side = GetOrCreateSideState(self);
            if (side && type != D3D12_QUERY_TYPE_TIMESTAMP && side->openNativeQueries) --side->openNativeQueries;
            RetainQueryHeapDedup(side, nativeHeap.Get());
            if (IsOcclusionQueryType(type)) {
                g_queryPredCounters.endOcclusion.fetch_add(1ull, std::memory_order_relaxed);
            } else if (type == D3D12_QUERY_TYPE_TIMESTAMP) {
                g_queryPredCounters.endTimestamp.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                g_queryPredCounters.endOther.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        return;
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
    const bool hasNativeHeap = TryAcquireNativeQueryHeap(self, pQueryHeap, nativeHeap);
    if (!hasNativeHeap || !dstNative || strideBytes == 0ull ||
        !IsQueryTypeAllowedOnList(type, listType, /*isBegin=*/false) ||
        (alignedDestinationBufferOffset % 8ull) != 0ull ||
        numQueries > (UINT64_MAX / strideBytes)) {
        g_queryPredCounters.resolveSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    const UINT64 totalBytes = static_cast<UINT64>(numQueries) * strideBytes;
    UINT64 nativeOffset = alignedDestinationBufferOffset;
    const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
    D3D12_HEAP_PROPERTIES dstHeap{};
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !dstBinding.TranslateRange(nativeOffset, totalBytes) ||
        nativeOffset % sizeof(UINT64) != 0ull || nativeOffset > dstDesc.Width ||
        totalBytes > dstDesc.Width - nativeOffset ||
        FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr))) {
        g_queryPredCounters.resolveSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    FlushPendingBarriersIfAny(self);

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
            nativeHeap.Get(), type, startIndex, numQueries,
            dstNative, nativeOffset);
        barrierCtx.Restore(self->desktop.Get());
        self->NotifyIndirectClampBarrierOrWrite(dstNative);
        RetainQueryHeapDedup(side, nativeHeap.Get());
        RetainTransferResourceDedup(self->transferResources, dstNative);
        pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
            dstNative, nativeOffset, nativeOffset + totalBytes);
        if (dstProxy && dstProxy->ActiveCpuAddress()) {
            // CopyBufferRegion inside TryQueueBufferCpuReadback is predicated by D3D12;
            // temporarily suspend active predication so query readbacks are never culled.
            const bool suspendPred = (listType != D3D12_COMMAND_LIST_TYPE_COPY &&
                                      side && side->predicationBuffer != nullptr);
            if (suspendPred) {
                self->desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
            }
            TryQueueBufferCpuReadback(
                self, side, rawDstRes, dstNative,
                alignedDestinationBufferOffset, nativeOffset, totalBytes, {.forceSmallDefault = true});
            if (suspendPred) {
                self->desktop->SetPredication(
                    side->predicationBuffer, side->predicationOffset, side->predicationOp);
            }
        }
        g_queryPredCounters.resolveDirect.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    // Desktop D3D12 forbids ResolveQueryData directly into UPLOAD / GPU_UPLOAD heaps.
    // Stage through a READBACK slice (permanently COPY_DEST) and publish into title UMA RAM
    // on queue completion so CPU query reads never observe stale zeros.
    ComPtr<ID3D12Resource> stagingRb;
    UINT64 stagingOffset = 0ull;
    if (TryStageUploadQueryResolveReadback(
            self, side, rawDstRes, dstNative,
            alignedDestinationBufferOffset, totalBytes, stagingRb, stagingOffset) &&
        stagingRb) {
        self->desktop->ResolveQueryData(
            nativeHeap.Get(), type, startIndex, numQueries,
            stagingRb.Get(), stagingOffset);
        RetainQueryHeapDedup(side, nativeHeap.Get());
        RetainTransferResourceDedup(self->transferResources, stagingRb.Get());
        RetainTransferResourceDedup(self->transferResources, dstNative);
        g_queryPredCounters.resolveUploadStaged.fetch_add(1ull, std::memory_order_relaxed);
    } else {
        g_queryPredCounters.resolveUploadNoCpu.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void STDMETHODCALLTYPE VTableSetPredicationX(
    ScarlettCommandList* self, ID3D12Resource* pBuffer, UINT64 alignedBufferOffset,
    D3D12_PREDICATION_OP operation)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetPredicationX", 0xF8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            alignedBufferOffset, static_cast<UINT>(operation));
        return;
    }
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY || !self->desktop) {
        return;
    }
    FlushPendingBarriersIfAny(self);

    auto clearDesktopPredication = [&]() noexcept {
        if (auto* s = FindSideState(self)) {
            s->predicationBuffer = nullptr;
        }
        self->desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    };

    if (!pBuffer) {
        clearDesktopPredication();
        g_queryPredCounters.predicationClear.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    if (!IsHardwarePredicationEnabled()) {
        clearDesktopPredication();
        g_queryPredCounters.predicationDisabledEnv.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    using Resource = pc_compat::ScarlettResource;
    auto* const predProxy = Resource::TryFromResource(pBuffer);
    const auto binding = predProxy ? predProxy->AcquireNativeBufferBinding() :
        Resource::NativeBufferBinding{ComPtr<ID3D12Resource>(pBuffer)};
    ID3D12Resource* const nativeBuf = binding.native.Get();
    UINT64 nativeOffset = alignedBufferOffset;
    if (!nativeBuf || (alignedBufferOffset % 8ull) != 0ull ||
        !binding.TranslateRange(nativeOffset, sizeof(UINT64)) || nativeOffset % sizeof(UINT64) != 0ull ||
        (operation != D3D12_PREDICATION_OP_EQUAL_ZERO &&
         operation != D3D12_PREDICATION_OP_NOT_EQUAL_ZERO)) {
        clearDesktopPredication();
        g_queryPredCounters.predicationSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    const D3D12_RESOURCE_DESC desc = nativeBuf->GetDesc();
    D3D12_HEAP_PROPERTIES predHeap{};
    CommandListCoreSideState* const side = GetOrCreateSideState(self);
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        nativeOffset > desc.Width ||
        sizeof(UINT64) > desc.Width - nativeOffset ||
        FAILED(GetBufferBackingHeapProperties(*nativeBuf, &predHeap, nullptr))) {
        clearDesktopPredication();
        g_queryPredCounters.predicationSkippedInvalid.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

    // Never bind UPLOAD / GPU_UPLOAD / READBACK heaps to hardware SetPredication:
    // ResolveQueryData cannot target UPLOAD/GPU_UPLOAD directly on desktop D3D12,
    // so binding them would read stale zero predicates and false-cull real draws.
    if (predHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
        predHeap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
        predHeap.Type == D3D12_HEAP_TYPE_READBACK ||
        !CanTransitionCommonCopyResource(nativeBuf, side)) {
        clearDesktopPredication();
        g_queryPredCounters.predicationSkippedHeap.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }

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

    RetainTransferResourceDedup(self->transferResources, nativeBuf);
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
        "gs=%llu/%llu/%llu/%llu al=%llu lay=%llu) rb=%llu(%llu/%llu)",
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
        load(g_barrierCounters.rbCalls),
        load(g_barrierCounters.rbGlobalUav),
        load(g_barrierCounters.rbTargetedUav));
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
    ScarlettCommandList* self, ID3D12Resource* pResource, const D3D12_DISCARD_REGION*)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("DiscardResourceX", 0x1B8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(pResource));
        return;
    }
    // DiscardResource is a driver optimization hint that requires non-COMMON resource
    // states in Desktop D3D12 Debug Layer; safely treat as a no-op under the COMMON invariant.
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

} // namespace pc_compat::d3d12_internal
