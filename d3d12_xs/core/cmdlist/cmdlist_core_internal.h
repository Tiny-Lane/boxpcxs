#pragma once

// Private cross-TU contract shared by the split command-list core modules:
// - core/cmdlist/cmdlist_side_state.cpp
// - core/cmdlist/cmdlist_barriers_queries.cpp
// - core/d3d12_xs_cmdlist_core.cpp

#include "../d3d12_xs_internal.h"
#include "../cmdlist_telemetry.h"
#include "../queue_state/queue_recorded_sync.h"
#include "../../scarlett_command_allocator.h"
#include "../../memory/scarlett_texture_readback.h"
#include "../../hwrt/scarlett_hwrt.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::cmdlist_core_detail {

// The standard ABI is also used by wrappers with replayable guest bindings.
inline bool UsesNativeOnlyStandardRecording(const ScarlettCommandList* list) noexcept
{
    return list && list->standardView && !list->pipelineRegistry && !list->computeRegistry;
}

inline constexpr uint32_t kDirtyGraphicsRootC32 = 1u << 0u;
inline constexpr uint32_t kDirtyCompute         = 1u << 1u;
inline constexpr uint32_t kDirtyGraphicsRec     = 1u << 2u;
inline constexpr uint32_t kDirtyClearAttach     = 1u << 4u;
inline constexpr uint32_t kDirtyIa              = 1u << 5u;
inline constexpr uint32_t kDirtyTimestamps      = 1u << 6u;
inline constexpr uint32_t kDirtyDescHeaps       = 1u << 7u;
inline constexpr uint32_t kDirtyDrawOrIndirect  = 1u << 8u;
inline constexpr uint32_t kDirtyTransfers       = 1u << 9u;
inline constexpr uint32_t kDirtyFrameWrites     = 1u << 10u;
inline constexpr uint32_t kDirtyScratchArena    = 1u << 11u;
inline constexpr uint32_t kDirtyClearRes        = 1u << 12u;
// Observable work in the current native part, not cumulative reset bookkeeping.
inline constexpr uint32_t kDirtyNativeSegmentWork = 1u << 13u;

struct CmdListGpuActivePool;

enum class HeapTransitionClass : uint8_t {
    Uncached,
    Transitionable,
    Upload,
    Readback,
    Unknown,
};

struct CommandListCoreSideState {
    static constexpr uint32_t kMaxPendingBarriers = 64u;
    static constexpr uint32_t kVerifiedResCap = 64u;
    static constexpr uint32_t kVerifiedHeapCap = 8u;

    struct VerifiedClearHeap {
        ID3D12DescriptorHeap* heap = nullptr;
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        UINT numDescriptors = 0u;
        SIZE_T cpuStart = 0u;
    };

    struct VerifiedResourceMeta {
        bool hasDesc = false;
        bool retainedInTransfer = false;
        bool retainedInClear = false;
        uint8_t clearRestoreCommon = 0u;  // 0=unknown, 1=no, 2=yes
        uint8_t isBuffer = 0u;            // 0=unknown, 1=texture/other, 2=buffer
        HeapTransitionClass heapTransitionClass = HeapTransitionClass::Uncached;
        D3D12_RESOURCE_DESC desc{};
    };

    std::array<D3D12_RESOURCE_BARRIER, kMaxPendingBarriers> pendingBarriers{};
    uint32_t pendingBarrierCount = 0u;
    bool pendingRegistered = false;
    uint32_t dirtyFlags = 0u;
    std::vector<pc_compat::PlacedBufferReadback> placedBufferReadbacks;
    std::vector<std::shared_ptr<hwrt::CompactionReadbackBatch>> hwrtCompactionReadbacks;
    std::vector<ComPtr<ID3D12QueryHeap>> retainedQueryHeaps;
    std::vector<ComPtr<IUnknown>> retainedClearLeases;
    std::vector<ScarlettRecordedValueWait> recordedValueWaits;
    std::vector<ScarlettRecordedValueWrite> recordedValueWrites;
    struct PrivateDataEntry {
        GUID guid{};
        std::vector<uint8_t> bytes;
        ComPtr<IUnknown> iface;
        bool isInterface = false;
    };
    std::wstring debugName;
    bool hasDebugName = false;
    std::vector<PrivateDataEntry> privateData;
    bool sealingValuePrefix = false;
    UINT openNativeQueries = 0;
    UINT openNativeOcclusionQueries = 0;
    UINT openNativePipelineStatisticsQueries = 0;
    bool depthTwinPipelineStatisticsConflict = false;
    ID3D12Resource* predicationBuffer = nullptr;
    UINT64 predicationOffset = 0;
    D3D12_PREDICATION_OP predicationOp = D3D12_PREDICATION_OP_EQUAL_ZERO;
    bool hasShadingRate = false;
    UINT shadingRate = D3D12_SHADING_RATE_1X1;
    std::array<UINT, 2> shadingRateCombiners{};
    bool hasListType = false;
    D3D12_COMMAND_LIST_TYPE listType = D3D12_COMMAND_LIST_TYPE_DIRECT;
    UINT cachedRtvStride = 0u;
    UINT cachedDsvStride = 0u;
    std::shared_ptr<CmdListGpuActivePool> cachedActiveQueryPool;
    CmdListGpuActivePool* activeQueryPool = nullptr;
    ComPtr<IUnknown> activeQueryLease;
    uint32_t activeQuerySlot = UINT32_MAX;
    bool activeQueryResolved = false;
    bool activeQueryInitialized = false;
    SRWLOCK deferredOpenTokenLock = SRWLOCK_INIT;
    std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> deferredOpenToken;
    SRWLOCK allocatorReclaimTokenLock = SRWLOCK_INIT;
    std::shared_ptr<pc_compat::ScarlettAllocatorReclaimToken> allocatorReclaimToken;

    void SetDeferredOpenToken(std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> token) noexcept
    {
        AcquireSRWLockExclusive(&deferredOpenTokenLock);
        deferredOpenToken = std::move(token);
        ReleaseSRWLockExclusive(&deferredOpenTokenLock);
    }

    std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> TakeDeferredOpenToken() noexcept
    {
        AcquireSRWLockExclusive(&deferredOpenTokenLock);
        auto token = std::move(deferredOpenToken);
        ReleaseSRWLockExclusive(&deferredOpenTokenLock);
        return token;
    }

    void SetAllocatorReclaimToken(std::shared_ptr<pc_compat::ScarlettAllocatorReclaimToken> token) noexcept
    {
        std::shared_ptr<pc_compat::ScarlettAllocatorReclaimToken> old;
        AcquireSRWLockExclusive(&allocatorReclaimTokenLock);
        old = std::move(allocatorReclaimToken);
        allocatorReclaimToken = std::move(token);
        ReleaseSRWLockExclusive(&allocatorReclaimTokenLock);
        if (old) {
            old->Detach();
        }
    }

    void DetachAllocatorReclaimToken() noexcept
    {
        std::shared_ptr<pc_compat::ScarlettAllocatorReclaimToken> old;
        AcquireSRWLockExclusive(&allocatorReclaimTokenLock);
        old = std::move(allocatorReclaimToken);
        ReleaseSRWLockExclusive(&allocatorReclaimTokenLock);
        if (old) {
            old->Detach();
        }
    }
    char firstFailureOp[48]{};
    UINT firstFailureSlot = 0u;
    UINT_PTR firstFailureRva = 0u;
    HRESULT firstFailureHr = S_OK;

    std::array<ID3D12Resource*, kVerifiedResCap> verifiedResPtrs{};
    std::array<VerifiedResourceMeta, kVerifiedResCap> verifiedResMeta{};
    uint32_t verifiedResCount = 0u;
    uint32_t verifiedResCursor = 0u;

    std::array<VerifiedClearHeap, kVerifiedHeapCap> verifiedClearHeaps{};
    uint32_t verifiedHeapCount = 0u;
    uint32_t verifiedHeapCursor = 0u;

    VerifiedResourceMeta* FindVerifiedResource(ID3D12Resource* res) noexcept
    {
        for (uint32_t i = 0u; i < verifiedResCount; ++i) {
            if (verifiedResPtrs[i] == res) {
                return &verifiedResMeta[i];
            }
        }
        return nullptr;
    }

    VerifiedResourceMeta* RecordVerifiedResource(
        ID3D12Resource* res, const D3D12_RESOURCE_DESC* optDesc = nullptr,
        bool retainedInTransfer = false) noexcept
    {
        if (!res) {
            return nullptr;
        }
        if (auto* existing = FindVerifiedResource(res)) {
            if (optDesc && !existing->hasDesc) {
                existing->desc = *optDesc;
                existing->hasDesc = true;
                existing->isBuffer = (optDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
            }
            if (retainedInTransfer) {
                existing->retainedInTransfer = true;
            }
            return existing;
        }
        verifiedResPtrs[verifiedResCursor] = res;
        auto& slot = verifiedResMeta[verifiedResCursor];
        slot.retainedInTransfer = retainedInTransfer;
        slot.retainedInClear = false;
        slot.clearRestoreCommon = 0u;
        slot.heapTransitionClass = HeapTransitionClass::Uncached;
        if (optDesc) {
            slot.desc = *optDesc;
            slot.hasDesc = true;
            slot.isBuffer = (optDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) ? 2u : 1u;
        } else {
            slot.hasDesc = false;
            slot.isBuffer = 0u;
        }
        verifiedResCursor = (verifiedResCursor + 1u) & (kVerifiedResCap - 1u);
        if (verifiedResCount < kVerifiedResCap) {
            ++verifiedResCount;
        }
        return &slot;
    }

    const VerifiedClearHeap* FindVerifiedHeap(
        ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type) const noexcept
    {
        for (uint32_t i = 0u; i < verifiedHeapCount; ++i) {
            if (verifiedClearHeaps[i].heap == heap && verifiedClearHeaps[i].type == type) {
                return &verifiedClearHeaps[i];
            }
        }
        return nullptr;
    }

    void RecordVerifiedHeap(
        ID3D12DescriptorHeap* heap, D3D12_DESCRIPTOR_HEAP_TYPE type,
        UINT numDescriptors, SIZE_T cpuStart) noexcept
    {
        if (!heap) {
            return;
        }
        verifiedClearHeaps[verifiedHeapCursor] = VerifiedClearHeap{heap, type, numDescriptors, cpuStart};
        verifiedHeapCursor = (verifiedHeapCursor + 1u) & (kVerifiedHeapCap - 1u);
        if (verifiedHeapCount < kVerifiedHeapCap) {
            ++verifiedHeapCount;
        }
    }

    void ClearPerResetCaches() noexcept
    {
        if (verifiedResCount > 0u) {
            verifiedResCount = 0u;
            verifiedResCursor = 0u;
        }
        if (verifiedHeapCount > 0u) {
            verifiedHeapCount = 0u;
            verifiedHeapCursor = 0u;
        }
    }

    void ClearFirstFailure() noexcept
    {
        firstFailureOp[0] = '\0';
        firstFailureSlot = 0u;
        firstFailureRva = 0u;
        firstFailureHr = S_OK;
    }
};

struct CmdListGpuActivePool {
    static constexpr uint32_t kMaxSlots = 4096u;

    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12QueryHeap> queryHeap;
    ComPtr<ID3D12Resource> readback;
    const unsigned char* mappedReadback = nullptr;
    UINT64 frequencyHz = 0ull;
    static constexpr uint32_t kSlotWords = kMaxSlots / 64u;
    std::array<std::atomic<UINT64>, kSlotWords> occupied{};
    std::atomic<uint32_t> nextWord{0u};
    bool failed = false;

    ~CmdListGpuActivePool();
    uint32_t AllocateSlot() noexcept;
    void FreeSlot(uint32_t slot) noexcept;
};

// A slot belongs to the closed recording and every submitted replay of it.
// Returning it on Reset alone would allow an unrelated queue to overwrite
// the query/readback before the GPU has finished the previous generation.
struct CmdListGpuActiveLease final : IUnknown {
    std::atomic<ULONG> refs{1u};
    std::shared_ptr<CmdListGpuActivePool> pool;
    uint32_t slot;
    bool resolved = false;
    ComPtr<ID3D12Fence> retirementFence;
    UINT64 retirementValue = 0;

    CmdListGpuActiveLease(const std::shared_ptr<CmdListGpuActivePool>& p, uint32_t s) noexcept;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override;
    ULONG STDMETHODCALLTYPE AddRef() noexcept override;
    ULONG STDMETHODCALLTYPE Release() noexcept override;
};

// Single-definition shared state owned by cmdlist_side_state.cpp.
extern std::atomic<uint32_t> g_listsWithPendingBarriers;

// Per-command-list side-state registry and GPU active-time query pool accessors (cmdlist_side_state.cpp).
std::shared_ptr<CmdListGpuActivePool> GetOrCreateCmdListGpuActivePool(ScarlettCommandList* self) noexcept;

CommandListCoreSideState* FindSideState(const ScarlettCommandList* list) noexcept;
CommandListCoreSideState* GetOrCreateSideState(const ScarlettCommandList* list) noexcept;
bool AcquireSmallBufferReadback(ID3D12Device* device, UINT64 bytes,
    ComPtr<ID3D12Resource>& buffer, UINT64& offset) noexcept;
void DestroySideState(const ScarlettCommandList* list) noexcept;

inline bool DepthTwinSyncRequiresCopy(const ScarlettCommandList& list) noexcept
{
    // Callers of an exposed native list can begin queries outside our wrappers.
    const auto* side = FindSideState(&list);
    return list.externalNativeUsedInRecording || (side && side->openNativeOcclusionQueries != 0u);
}

inline bool* DepthTwinPipelineStatisticsConflict(
    const ScarlettCommandList& list, bool isDepthStencil) noexcept
{
    auto* side = isDepthStencil ? FindSideState(&list) : nullptr;
    return side && side->openNativePipelineStatisticsQueries != 0u
        ? &side->depthTwinPipelineStatisticsConflict : nullptr;
}

void FlushPendingBarriersLocked(ScarlettCommandList* self, CommandListCoreSideState& side) noexcept;
void ClearPendingBarriersDiscard(CommandListCoreSideState* side) noexcept;

inline void MarkListDirty(const ScarlettCommandList* list, uint32_t bits) noexcept
{
    if (auto* side = GetOrCreateSideState(list)) {
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
    }
}

inline void PrepareWorkAndMarkDirty(ScarlettCommandList* self, uint32_t bits) noexcept
{
    if (!self) {
        return;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
        bits |= kDirtyNativeSegmentWork;
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
    }
}

inline D3D12_COMMAND_LIST_TYPE GetCachedListType(ScarlettCommandList* self) noexcept
{
    if (!self || !self->desktop) {
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if (!side->hasListType) {
            side->listType = self->desktop->GetType();
            side->hasListType = true;
        }
        return side->listType;
    }
    return self->desktop->GetType();
}

inline D3D12_COMMAND_LIST_TYPE GetCachedListTypeFromSide(
    ScarlettCommandList* self, CommandListCoreSideState& side) noexcept
{
    if (!side.hasListType && self && self->desktop) {
        side.listType = self->desktop->GetType();
        side.hasListType = true;
    }
    return side.listType;
}

inline void FlushPendingBarriersIfAny(ScarlettCommandList* self) noexcept
{
    if (g_listsWithPendingBarriers.load(std::memory_order_relaxed) == 0u || !self) {
        return;
    }
    if (auto* side = FindSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
    }
}

// Native helpers outside the tracker may rely on a texture's resting state.
inline void RestoreTrackedTexture(ScarlettCommandList& list, ID3D12Resource* resource) noexcept
{
    if (list.desktop && list.textureStates.IsTracked(resource)) {
        FlushPendingBarriersIfAny(&list);
        list.textureStates.RestoreResource(*list.desktop.Get(), resource);
    }
}

// Barrier sanitization, pending-barrier queue, and cached resource metadata (cmdlist_side_state.cpp).
D3D12_RESOURCE_STATES SanitizeDesktopResourceStates(
    D3D12_RESOURCE_STATES raw, D3D12_COMMAND_LIST_TYPE listType) noexcept;
D3D12_RESOURCE_BARRIER_FLAGS SanitizeDesktopBarrierFlags(
    D3D12_RESOURCE_BARRIER_TYPE type, D3D12_RESOURCE_BARRIER_FLAGS rawFlags) noexcept;
HeapTransitionClass QueryHeapTransitionClassCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept;
bool IsUploadOrReadbackHeapResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept;
void EnqueueNativeBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    const D3D12_RESOURCE_BARRIER& barrier,
    bool notifyIndirectClamp = true) noexcept;

bool HasClearRestoreCommonTag(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept;
bool IsBufferResourceCached(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept;
bool CanTransitionCommonCopyResource(
    ID3D12Resource* resource, CommandListCoreSideState* side = nullptr) noexcept;

struct CommonCopyBarrierContext {
    D3D12_RESOURCE_BARRIER pre[2]{};
    D3D12_RESOURCE_BARRIER post[2]{};
    UINT count = 0u;
    bool emitted = false;

    void AddTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        CommandListCoreSideState* side = nullptr,
        D3D12_RESOURCE_STATES previous = D3D12_RESOURCE_STATE_COMMON) noexcept
    {
        if (res && previous != copyState && count < 2u && CanTransitionCommonCopyResource(res, side)) {
            AddKnownTransition(res, subresource, copyState, previous);
        }
    }

    // For callers that already verified this resource can transition.
    void AddKnownTransition(
        ID3D12Resource* res, UINT subresource, D3D12_RESOURCE_STATES copyState,
        D3D12_RESOURCE_STATES previous) noexcept
    {
        if (!res || previous == copyState || count >= 2u) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = res;
        b.Transition.Subresource = subresource;
        b.Transition.StateBefore = previous;
        b.Transition.StateAfter = copyState;
        pre[count] = b;
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        post[count] = b;
        ++count;
    }

    static HRESULT PreSync(
        ID3D12GraphicsCommandList* list, ID3D12Resource*, bool, void* ctx) noexcept
    {
        auto* self = static_cast<CommonCopyBarrierContext*>(ctx);
        if (self && list && self->count > 0u && !self->emitted) {
            list->ResourceBarrier(self->count, self->pre);
            self->emitted = true;
        }
        return S_OK;
    }

    void Restore(ID3D12GraphicsCommandList* list) noexcept
    {
        if (list && emitted && count > 0u) {
            list->ResourceBarrier(count, post);
            emitted = false;
        }
    }
};

// Transfer retention and CPU readback queueing.
// Unified transferResources registration, defined inline here so partial-link
// test executables that link cross_format_alias_twins.obj do not depend on
// the cmdlist_side_state translation unit. Single-resource form: false for a
// null resource or an allocation failure; true when already retained by the
// full scan or newly appended. Span form retains each missing resource in
// order and, on allocation failure, restores the initial size and returns
// E_OUTOFMEMORY. The plural name avoids overload ambiguity with the
// single-resource form for array arguments.
inline bool RetainTransferResourceDedup(
    std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return false;
    }
    const size_t n = retained.size();
    for (size_t i = n; i > 0u; --i) {
        if (retained[i - 1u].Get() == resource) {
            return true;
        }
    }
    try {
        retained.emplace_back(resource);
        return true;
    } catch (...) {
        return false;
    }
}
inline HRESULT RetainTransferResourcesDedup(
    std::vector<ComPtr<ID3D12Resource>>& retained,
    std::span<ID3D12Resource* const> resources) noexcept
{
    const auto initialCount = retained.size();
    for (auto* resource : resources) {
        if (!RetainTransferResourceDedup(retained, resource)) {
            retained.resize(initialCount);
            return E_OUTOFMEMORY;
        }
    }
    return S_OK;
}
inline bool RetainTransferResourceDedup(
    ScarlettCommandList& list,
    ID3D12Resource* resource) noexcept
{
    return list.RetainTransferResource(resource);
}
inline HRESULT RetainTransferResourcesDedup(
    ScarlettCommandList& list,
    std::span<ID3D12Resource* const> resources) noexcept
{
    return list.RetainTransferResources(resources);
}
inline void RollbackTransferResources(
    ScarlettCommandList& list,
    std::size_t checkpoint) noexcept
{
    list.RollbackTransferResources(checkpoint);
}
struct BufferReadbackOptions {
    bool forceSmallDefault = false;
    bool predicatedCopy = false;
    ID3D12Resource* stagedUpload = nullptr;
    UINT64 stagedUploadOffset = 0ull;
    std::shared_ptr<const PredicatedBufferCopyResult> predicateResult;
    // Caller-validated destination heap properties for the same native
    // resource; heap type cannot change between validation and queueing.
    const D3D12_HEAP_PROPERTIES* knownDstHeap = nullptr;
    // CopyMemory must publish the destination when the recording executes.
    bool requirePublication = false;
};
UINT64 UploadSamplerClasses(ScarlettCommandList& list, ID3D12DescriptorHeap* heap, bool compute) noexcept;
// Compute and graphics use the same per-list, fence-owned fault channel.
UINT64 ShaderFaultAddress(ScarlettCommandList& list, ID3D12Device* device, UINT64 shader) noexcept;

std::shared_ptr<const PredicatedBufferCopyResult> PreparePredicatedBufferCopyResult(ScarlettCommandList& self) noexcept;
bool TryQueueBufferCpuReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes,
    BufferReadbackOptions options = {}) noexcept;
enum class QueryResolveReadbackKind {
    UploadDestination,
    NativeMirror,
};
bool TryStageQueryResolveReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes,
    QueryResolveReadbackKind kind,
    ComPtr<ID3D12Resource>& outStagingRb,
    UINT64& outStagingOffset) noexcept;

// Value-prefix sealing owned by command-list lifecycle core (d3d12_xs_cmdlist_core.cpp).
HRESULT SealValuePrefix(ScarlettCommandList* self, CommandListCoreSideState& side);

// Barrier/query/clear vtable handlers implemented in cmdlist_barriers_queries.cpp.
struct ScarlettResourceBarrierSummary {
    ScarlettResourceBarrierSyncParams bottomOfPipe;
    ScarlettResourceBarrierSyncParams topOfPipe;
    UINT supplemental;
};

static_assert(sizeof(ScarlettResourceBarrierSummary) == 56u);
static_assert(offsetof(ScarlettResourceBarrierSummary, supplemental) == 48u);

void STDMETHODCALLTYPE VTableBeginQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index);
void STDMETHODCALLTYPE VTableEndQueryX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT index);
void STDMETHODCALLTYPE VTableResolveQueryDataX(
    ScarlettCommandList* self, void* pQueryHeap, UINT rawType, UINT startIndex,
    UINT numQueries, void* pDestinationBuffer, UINT64 alignedDestinationBufferOffset);
void STDMETHODCALLTYPE VTableSetPredicationX(
    ScarlettCommandList* self, ID3D12Resource* pBuffer, UINT64 alignedBufferOffset,
    D3D12_PREDICATION_OP operation);
void STDMETHODCALLTYPE VTableClearUnorderedAccessViewUintX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const UINT* values,
    UINT numRects,
    const D3D12_RECT* pRects);
void STDMETHODCALLTYPE VTableWaitValue32X(
    ScarlettCommandList* self,
    UINT_PTR address,
    UINT comparison,
    UINT32 referenceValue,
    UINT32 maskValue,
    UINT flags);
void STDMETHODCALLTYPE VTableClearUnorderedAccessViewFloatX(
    ScarlettCommandList* self,
    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle,
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle,
    ID3D12Resource* pResource,
    const FLOAT* values,
    UINT numRects,
    const D3D12_RECT* pRects);
void STDMETHODCALLTYPE VTableDiscardResourceX(
    ScarlettCommandList* self, ID3D12Resource* pResource, const D3D12_DISCARD_REGION* pRegion);
void STDMETHODCALLTYPE VTableResourceBarrierX0x460(
    ScarlettCommandList* self, UINT numBarriers, const D3D12_RESOURCE_BARRIER* barriers,
    UINT sharedFlags, ScarlettResourceBarrierSummary* summaryActions);

} // namespace pc_compat::d3d12_internal::cmdlist_core_detail
