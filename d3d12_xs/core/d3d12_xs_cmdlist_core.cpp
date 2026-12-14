// Command-list COM lifecycle, Close/Reset/ClearState, value-prefix sealing,
// scratch allocation, external pass notifications, submission object gathering,
// and ScarlettCommandList vtable construction.

#include "cmdlist/cmdlist_core_internal.h"
#include "cmdlist/cmdlist_barriers_state.h"
#include "uma/uma_buffer_refresh.h"
#include "gpu_pass_profiler.h"
#include "../scarlett_present_capture.h"
#include "../scarlett_command_allocator.h"
#include "../scarlett_fence.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../memory/scarlett_writable_buffer_publication.h"
#include "../memory/scarlett_writable_buffer_use.h"
#include "../scarlett_gpu_written_tracker.h"
#include "../../common/telemetry_file.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

void DumpDeviceRemovedForensics(ID3D12Device* dev, const char* contextTag) noexcept;

using namespace cmdlist_telemetry;
using namespace cmdlist_support;
using namespace cmdlist_core_detail;

void ScarlettCommandList::RecordRecentOpTrace(
    UINT32 seq, UINT8 kind, const uint8_t* sha8, UINT32 x, UINT32 y, UINT32 z,
    UINT64 detail, UINT8 flags, const uint8_t* pixelSha8, const void* nativePso) noexcept
{
    auto& slot = recentOps[seq % kRecentOpTraceCapacity];
    slot.seq = seq;
    slot.kind = kind;
    slot.flags = flags;
    slot.shaPrefix = {};
    if (sha8) {
        std::memcpy(slot.shaPrefix.data(), sha8, slot.shaPrefix.size());
    }
    slot.x = x;
    slot.y = y;
    slot.z = z;
    slot.detail = detail;
    if (activePassShared && sync_diag::UiTraceRequested() && pixelSha8) {
        const auto frame = activePassShared->NextCaptureFrame();
        if (sync_diag::IsUiTraceFrame(frame.scene, frame.present)) {
            UINT64 shader = 0, pixel = 0;
            std::memcpy(&shader, slot.shaPrefix.data(), sizeof(shader));
            std::memcpy(&pixel, pixelSha8, sizeof(pixel));
            const UINT64 list = sync_diag::Ptr(desktop.Get());
            const auto pair = [](UINT32 lo, UINT32 hi) noexcept {
                return UINT64(lo) | (UINT64(hi) << 32u);
            };
            sync_diag::NoteUi(sync_diag::UiDraw, frame.present, list, recordingGeneration,
                UINT64(seq) | (UINT64(kind) << 32u), shader, pair(x, y), pair(z, flags));
            sync_diag::NoteUi(sync_diag::UiTarget, list, recordingGeneration, seq, pixel,
                sync_diag::Ptr(nativePso),
                sync_diag::Ptr(desktopGfxCache.boundRtvCount ? desktopGfxCache.boundRtvResources[0] : nullptr),
                desktopGfxCache.boundRtvCount);
            for (UINT i = 0u; i < desktopGfxCache.boundScissorCount; ++i) {
                const auto& r = desktopGfxCache.boundScissors[i];
                sync_diag::NoteUi(sync_diag::UiScissor, list, recordingGeneration, seq, i,
                    pair(static_cast<UINT32>(r.left), static_cast<UINT32>(r.top)),
                    pair(static_cast<UINT32>(r.right), static_cast<UINT32>(r.bottom)), 1u);
            }
            for (UINT i = 0u; i < lastScissorCount && i < lastScissors.size(); ++i) {
                const auto& r = lastScissors[i];
                sync_diag::NoteUi(sync_diag::UiScissor, list, recordingGeneration, seq, i,
                    pair(static_cast<UINT32>(r.left), static_cast<UINT32>(r.top)),
                    pair(static_cast<UINT32>(r.right), static_cast<UINT32>(r.bottom)), 0u);
            }
            for (UINT i = 0u; i < desktopGfxCache.boundViewportCount; ++i) {
                const auto& v = desktopGfxCache.boundViewports[i];
                sync_diag::NoteUi(sync_diag::UiViewport, list, recordingGeneration, seq, i,
                    pair(std::bit_cast<UINT32>(v.TopLeftX), std::bit_cast<UINT32>(v.TopLeftY)),
                    pair(std::bit_cast<UINT32>(v.Width), std::bit_cast<UINT32>(v.Height)),
                    pair(std::bit_cast<UINT32>(v.MinDepth), std::bit_cast<UINT32>(v.MaxDepth)));
            }
        }
    }
    if (pc_compat::ScarlettGbufferCapture::TraceRecordingFrame(activePassShared
            ? activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) + 1u : 0u)) {
        UINT64 sha = 0;
        std::memcpy(&sha, slot.shaPrefix.data(), sizeof(sha));
        sync_diag::Note(sync_diag::NativeListRecentOp,
            sync_diag::Ptr(desktop.Get()), recordingGeneration, seq, sha,
            UINT64(x) | (UINT64(y) << 32),
            UINT64(z) | (UINT64(kind) << 32) | (UINT64(flags) << 40), detail);
        if (pixelSha8) {
            UINT64 pixel = 0;
            std::memcpy(&pixel, pixelSha8, sizeof(pixel));
            // Keep the pixel shader and attachments beside the operation. An indirect
            // draw's normal detail field is its argument offset, not the pixel shader.
            sync_diag::Note(sync_diag::CapturePixelBinding,
                sync_diag::Ptr(desktop.Get()), recordingGeneration, seq, pixel,
                sync_diag::Ptr(nativePso),
                sync_diag::Ptr(desktopGfxCache.boundRtvCount != 0u ? desktopGfxCache.boundRtvResources[0] : nullptr),
                sync_diag::Ptr(desktopGfxCache.boundHasDsv ? clearAttachments.depth.resource.Get() : nullptr));
        }
    }
}

namespace {

template <class Vec>
inline void ClearVectorCapped(Vec& v, size_t maxRetainedCap) noexcept
{
    if (v.data() == nullptr) {
        return;
    }
    if (v.capacity() > maxRetainedCap) {
        Vec{}.swap(v);
    } else if (!v.empty()) {
        v.clear();
    }
}

inline void ResetBoundAttachmentsInPlace(pc_compat::ScarlettBoundAttachments& attachments) noexcept
{
    for (auto& view : attachments.color) {
        if (view.resource || view.heap || view.handle.ptr != 0u) {
            view.resource.Reset();
            view.heap.Reset();
            view.handle.ptr = 0u;
            view.format = DXGI_FORMAT_UNKNOWN;
            view.mipSlice = 0u;
            view.planeSlice = 0u;
            view.dsvFlags = D3D12_DSV_FLAG_NONE;
        }
    }
    if (attachments.depth.resource || attachments.depth.heap || attachments.depth.handle.ptr != 0u) {
        attachments.depth.resource.Reset();
        attachments.depth.heap.Reset();
        attachments.depth.handle.ptr = 0u;
        attachments.depth.format = DXGI_FORMAT_UNKNOWN;
        attachments.depth.mipSlice = 0u;
        attachments.depth.planeSlice = 0u;
        attachments.depth.dsvFlags = D3D12_DSV_FLAG_NONE;
    }
    attachments.count = 0u;
}

inline bool HasAnyVbCloseRefreshNeeded(const ScarlettCommandList* self) noexcept
{
    for (const auto& region : self->vertexBufferStaging.regions) {
        if (region.needsCloseRefresh && region.resource && region.sizeInBytes != 0u) {
            return true;
        }
    }
    return false;
}

template <size_t Size>
void AppendCloseFailLogLine(const char (&msg)[Size], int len) noexcept
{
    if (len <= 0) return;
    OutputDebugStringA(msg);
    // snprintf returns the full length even when the output buffer was truncated.
    const size_t bytes = (std::min)(static_cast<size_t>(len), Size - 1u);
    (void)AppendTelemetryBytes(L".close_fail.txt", msg, bytes);
}

struct PooledNativeCommandList {
    const ActivePassSharedState* session = nullptr;
    ID3D12Device* device = nullptr;
    UINT nodeMask = 0u;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0ull;
};

struct NativeCommandListPool {
    static constexpr size_t kMaxEntriesPerSession = 64u;
    static constexpr size_t kMaxEntriesTotal = 256u;

    SRWLOCK lock = SRWLOCK_INIT;
    std::vector<PooledNativeCommandList> entries;
    std::atomic<bool> shuttingDown{false};

    static bool IsPoolableType(D3D12_COMMAND_LIST_TYPE type) noexcept
    {
        return type == D3D12_COMMAND_LIST_TYPE_DIRECT ||
               type == D3D12_COMMAND_LIST_TYPE_COMPUTE ||
               type == D3D12_COMMAND_LIST_TYPE_COPY;
    }

    bool TryAcquireIdle(const ActivePassSharedState* session,
                        ID3D12Device* device,
                        UINT nodeMask,
                        D3D12_COMMAND_LIST_TYPE type,
                        ID3D12CommandAllocator* allocator,
                        ID3D12PipelineState* initialState,
                        ComPtr<ID3D12GraphicsCommandList>& outList) noexcept
    {
        if (!session || !device || !allocator || !IsPoolableType(type) ||
            shuttingDown.load(std::memory_order_acquire)) {
            return false;
        }
        ComPtr<ID3D12GraphicsCommandList> candidate;
        ComPtr<ID3D12Fence> droppedFence;
        std::vector<PooledNativeCommandList> toDrop;
        AcquireSRWLockExclusive(&lock);
        if (!shuttingDown.load(std::memory_order_acquire)) {
            for (size_t i = 0u; i < entries.size();) {
                auto& e = entries[i];
                if (e.session != session || e.device != device ||
                    e.nodeMask != nodeMask || e.type != type) {
                    ++i;
                    continue;
                }
                bool idle = !e.fence || e.fenceValue == 0ull;
                bool removed = false;
                if (!idle) {
                    const UINT64 done = e.fence->GetCompletedValue();
                    if (done == UINT64_MAX) {
                        removed = true;
                    } else if (done >= e.fenceValue) {
                        idle = true;
                    }
                }
                if (removed) {
                    try {
                        toDrop.push_back(std::move(e));
                    } catch (...) {
                    }
                    if (i + 1u < entries.size()) {
                        e = std::move(entries.back());
                    }
                    entries.pop_back();
                    continue;
                }
                if (idle) {
                    candidate = std::move(e.list);
                    droppedFence = std::move(e.fence);
                    if (i + 1u < entries.size()) {
                        e = std::move(entries.back());
                    }
                    entries.pop_back();
                    break;
                }
                ++i;
            }
        }
        ReleaseSRWLockExclusive(&lock);
        // Release any dropped COM objects outside the lock.
        toDrop.clear();
        droppedFence.Reset();
        if (!candidate) {
            return false;
        }
        if (SUCCEEDED(candidate->Reset(allocator, initialState))) {
            outList = std::move(candidate);
            return true;
        }
        return false;
    }

    void Recycle(const ActivePassSharedState* session,
                 ID3D12Device* device,
                 UINT nodeMask,
                 D3D12_COMMAND_LIST_TYPE type,
                 ComPtr<ID3D12GraphicsCommandList>&& list,
                 ComPtr<ID3D12Fence>&& fence,
                 UINT64 fenceValue) noexcept
    {
        if (!session || !device || !list || !IsPoolableType(type) ||
            shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        if (fence && fenceValue != 0ull) {
            const UINT64 done = fence->GetCompletedValue();
            if (done == UINT64_MAX) {
                return;
            }
            if (done >= fenceValue) {
                fence.Reset();
                fenceValue = 0ull;
            }
        } else {
            fence.Reset();
            fenceValue = 0ull;
        }
        AcquireSRWLockExclusive(&lock);
        if (!shuttingDown.load(std::memory_order_acquire) &&
            entries.size() < kMaxEntriesTotal) {
            size_t sessionCount = 0u;
            for (const auto& e : entries) {
                if (e.session == session) {
                    ++sessionCount;
                }
            }
            if (sessionCount < kMaxEntriesPerSession) {
                try {
                    entries.push_back(PooledNativeCommandList{
                        session, device, nodeMask, type,
                        std::move(list), std::move(fence), fenceValue});
                } catch (...) {
                }
            }
        }
        ReleaseSRWLockExclusive(&lock);
    }

    void PurgeForSession(const ActivePassSharedState* session) noexcept
    {
        if (!session || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        std::vector<PooledNativeCommandList> removed;
        AcquireSRWLockExclusive(&lock);
        if (!shuttingDown.load(std::memory_order_acquire)) {
            size_t writeIdx = 0u;
            for (size_t i = 0u; i < entries.size(); ++i) {
                if (entries[i].session == session) {
                    try {
                        removed.push_back(std::move(entries[i]));
                    } catch (...) {
                        static_cast<void>(entries[i].list.Detach());
                        static_cast<void>(entries[i].fence.Detach());
                    }
                } else {
                    if (writeIdx != i) {
                        entries[writeIdx] = std::move(entries[i]);
                    }
                    ++writeIdx;
                }
            }
            entries.resize(writeIdx);
        }
        ReleaseSRWLockExclusive(&lock);
        removed.clear();
    }

    void DetachOnExit() noexcept
    {
        shuttingDown.store(true, std::memory_order_release);
        AcquireSRWLockExclusive(&lock);
        for (auto& e : entries) {
            static_cast<void>(e.list.Detach());
            static_cast<void>(e.fence.Detach());
        }
        entries.clear();
        ReleaseSRWLockExclusive(&lock);
    }
};

NativeCommandListPool& GetNativeCommandListPool() noexcept
{
    static auto* s_pool = new NativeCommandListPool();
    return *s_pool;
}

inline void MarkListDirtyFast(ScarlettCommandList* self, uint32_t bits) noexcept
{
    if (!self) {
        return;
    }
    if ((self->desktopGfxCache.fastDirtyFlagsSet & bits) == bits) {
        return;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
        self->desktopGfxCache.fastDirtyFlagsSet |= bits;
    }
}

template<bool MarksGpuWork = true>
inline void PrepareWorkAndMarkDirtyFast(ScarlettCommandList* self, uint32_t bits) noexcept
{
    if (!self) {
        return;
    }
    if constexpr (MarksGpuWork) bits |= kDirtyNativeSegmentWork;
    if ((self->desktopGfxCache.fastDirtyFlagsSet & bits) == bits &&
        g_listsWithPendingBarriers.load(std::memory_order_relaxed) == 0u) {
        return;
    }
    if (auto* side = GetOrCreateSideState(self)) {
        if (side->pendingBarrierCount > 0u) {
            FlushPendingBarriersLocked(self, *side);
        }
        if ((side->dirtyFlags & bits) != bits) {
            side->dirtyFlags |= bits;
        }
        self->desktopGfxCache.fastDirtyFlagsSet |= bits;
    }
}

} // namespace

bool RecordedCmdListNeedsDecayAfter(const ScarlettCommandList* list) noexcept
{
    // A list unconditionally requires an ExecuteCommandLists decay boundary
    // after it when it may have left any DEFAULT-heap resource implicitly
    // promoted to a write state (or modified via external/standard/compute/copy
    // work) without explicitly restoring it to COMMON before Close().
    // Pure read-only translated graphics lists (whose RTV/DSV targets and
    // indirect clamp scratch are explicitly restored to COMMON at Close())
    // return false here and are evaluated pairwise against the next list in
    // queue_exec_present.cpp for target/read-stage compatibility.
    if (!list ||
        list->standardView ||
        list->externalNativeUsedInRecording ||
        list->recordingOwner != nullptr ||
        !list->segmentObjects.empty() ||
        list->slotMemoryUsedInList ||
        list->hasUnrestoredDefaultWrite ||
        (list->indirectClampScratch != nullptr &&
         list->indirectClampScratch->NeedsFinalizeToCommon()) ||
        !list->scratchArenaBlocks.empty()) {
        return true;
    }
    const CommandListCoreSideState* const side = FindSideState(list);
    if (!side) {
        return false;
    }
    constexpr uint32_t kDecayWriteDirtyMask = kDirtyCompute | kDirtyScratchArena;
    if ((side->dirtyFlags & kDecayWriteDirtyMask) != 0u ||
        side->pendingBarrierCount != 0u ||
        !side->placedBufferReadbacks.empty() ||
        side->predicationBuffer != nullptr) {
        return true;
    }
    return false;
}

void PurgeNativeCommandListPoolForSession(const ActivePassSharedState* session) noexcept
{
    GetNativeCommandListPool().PurgeForSession(session);
}

void RestoreShadingRateAfterInternalBlit(ScarlettCommandList* list) noexcept
{
    if (!list || !list->desktop || list->closed) {
        return;
    }
    if (GetCachedListType(list) != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    if (const CommandListCoreSideState* const side = FindSideState(list);
        side && side->hasShadingRate) {
        ScarlettCommandList::SetShadingRateX(list, side->shadingRate, side->shadingRateCombiners.data());
    }
}

void AppendRecordedSideSubmissionObjects(const ScarlettCommandList* list,
                                         std::vector<IUnknown*>& keepAlive)
{
    if (const auto* side = FindSideState(list)) {
        for (const auto& heap : side->retainedQueryHeaps) {
            if (heap) keepAlive.push_back(heap.Get());
        }
        for (const auto& lease : side->retainedClearLeases) {
            if (lease) keepAlive.push_back(lease.Get());
        }
        if (side->activeQueryLease) keepAlive.push_back(side->activeQueryLease.Get());
    }
    if (list && list->gpuPassProfileLease) {
        keepAlive.push_back(list->gpuPassProfileLease.Get());
    }
    if (list && list->gbufferCaptureLease) {
        keepAlive.push_back(list->gbufferCaptureLease.Get());
    }
    if (list) {
        for (const auto& lease : list->gbufferDrawBeforeLeases) {
            keepAlive.push_back(lease.Get());
        }
    }
}

void TrackRecordedSideSubmission(const ScarlettCommandList* list,
                                 ID3D12Fence* fence, UINT64 value,
                                 ID3D12CommandQueue* queue, UINT64 frameToken) noexcept
{
    if (const auto* side = FindSideState(list)) {
        for (const auto& batch : side->hwrtCompactionReadbacks) hwrt::StampCompactionReadback(batch, fence, value);
        if (side->activeQueryLease) {
            auto* lease = static_cast<CmdListGpuActiveLease*>(side->activeQueryLease.Get());
            if (lease->resolved) {
                if (lease->retirementFence.Get() != fence) lease->retirementFence = fence;
                lease->retirementValue = value;
            }
        }
    }
    if (list && list->gpuPassProfileLease) {
        pc_compat::gpu_pass_profiler::StampLeaseFence(list->gpuPassProfileLease.Get(), fence, value);
    }
    if (list && (list->gbufferCaptureLease || !list->gbufferDrawBeforeLeases.empty())) {
        const auto frame = list->activePassShared
            ? list->activePassShared->NextCaptureFrame() : pc_compat::ScarlettCaptureFrame{};
        pc_compat::ScarlettGbufferCapture::StampLeaseFence(
            list->gbufferCaptureLease.Get(), fence, value, frame, queue, frameToken);
        for (const auto& lease : list->gbufferDrawBeforeLeases) {
            if (!pc_compat::ScarlettPassProbeCapture::TryStampFence(lease.Get(), fence, value,
                    frame, queue, frameToken, list->bindingIdentity, list->recordingGeneration)) {
                pc_compat::ScarlettGbufferCapture::StampLeaseFence(lease.Get(), fence, value, frame, queue, frameToken);
            }
        }
    }
}

std::span<const pc_compat::PlacedBufferReadback> RecordedPlacedBufferReadbacks(
    const ScarlettCommandList* list) noexcept
{
    auto* const side = FindSideState(list);
    if (side) {
        if (auto token = side->TakeDeferredOpenToken()) {
            if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByExec.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    return side ? std::span<const pc_compat::PlacedBufferReadback>(side->placedBufferReadbacks)
                : std::span<const pc_compat::PlacedBufferReadback>{};
}

// Crash-time flush only: execution may continue after the crash handler, so
// this entry never detaches pools. True process exit flushes through the
// telemetry collector's atexit path (Flush(true)).
void FlushInProcessTelemetryNow() noexcept
{
    cmdlist_telemetry::Flush(false);
    pc_compat::gpu_pass_profiler::FlushAndMaybeDetach();
}

void* ScarlettCommandList::Alloc40BitScratchBlock(SIZE_T sizeBytes) noexcept
{
    constexpr UINT64 kXbox40BitMaxEnd = 0x000000FFFFFFFFFFull;
    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
    static VirtualAlloc2Fn s_virtualAlloc2 = []() noexcept -> VirtualAlloc2Fn {
        HMODULE hKb = GetModuleHandleW(L"KernelBase.dll");
        if (!hKb) {
            hKb = LoadLibraryW(L"KernelBase.dll");
        }
        return hKb ? reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(hKb, "VirtualAlloc2")) : nullptr;
    }();
    if (s_virtualAlloc2) {
        MEM_ADDRESS_REQUIREMENTS req{};
        req.LowestStartingAddress = nullptr;
        req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<UINT_PTR>(kXbox40BitMaxEnd));
        req.Alignment = 0;
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        if (void* p = s_virtualAlloc2(GetCurrentProcess(), nullptr, sizeBytes,
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ext, 1u)) {
            return p;
        }
    }
    return VirtualAlloc(nullptr, sizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

void* STDMETHODCALLTYPE ScarlettCommandList::AllocateCommandBufferMemoryX(
    ScarlettCommandList* self, UINT sizeInBytes, UINT alignment)
{
    if (!self) {
        return nullptr;
    }
    if (self->closed) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            sizeInBytes, alignment);
        return nullptr;
    }
    const SIZE_T reqSize = sizeInBytes ? static_cast<SIZE_T>(sizeInBytes) : 16u;
    SIZE_T reqAlign = alignment > 16u ? static_cast<SIZE_T>(alignment) : 16u;
    if ((reqAlign & (reqAlign - 1u)) != 0u) {
        SIZE_T p2 = 16u;
        while (p2 < reqAlign && p2 < 65536u) {
            p2 <<= 1u;
        }
        reqAlign = p2;
    }
    if (reqAlign > 65536u) {
        reqAlign = 65536u;
    }
    auto alignUp = [](SIZE_T val, SIZE_T align) noexcept -> SIZE_T {
        return (val + (align - 1u)) & ~(align - 1u);
    };
    for (auto& blk : self->scratchArenaBlocks) {
        const SIZE_T aligned = alignUp(blk.cursor, reqAlign);
        if (aligned <= blk.capacity && reqSize <= blk.capacity - aligned) {
            blk.cursor = aligned + reqSize;
            MarkListDirty(self, kDirtyScratchArena);
            void* ptr = static_cast<std::byte*>(blk.base) + aligned;
            std::memset(ptr, 0, reqSize);
            return ptr;
        }
    }
    const SIZE_T allocSize = alignUp((std::max)(reqSize + reqAlign, static_cast<SIZE_T>(65536u)), 65536u);
    void* mem = Alloc40BitScratchBlock(allocSize);
    if (!mem) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_OUTOFMEMORY,
                            sizeInBytes, alignment);
        return nullptr;
    }
    ComPtr<IUnknown> lifetime;
    lifetime.Attach(new (std::nothrow) ScratchArenaLifetime(mem));
    if (!lifetime) {
        VirtualFree(mem, 0, MEM_RELEASE);
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_OUTOFMEMORY,
                            sizeInBytes, alignment);
        return nullptr;
    }
    try {
        self->scratchArenaBlocks.push_back(ScratchArenaBlock{mem, allocSize, reqSize, std::move(lifetime)});
        MarkListDirty(self, kDirtyScratchArena);
    } catch (const std::bad_alloc&) {
        self->RecordFailure("AllocateCommandBufferMemoryX", 0x4A0, _ReturnAddress(), E_OUTOFMEMORY,
                            sizeInBytes, alignment);
        return nullptr;
    }
    static std::atomic<uint64_t> s_scratchTrace{0};
    if (ShouldEmitHotDebugTrace() && pc_compat::ShouldSampleHotTrace(s_scratchTrace, false)) {
        pc_compat::Trace("[pc_compat] Scarlett slot 0x4A0 scratch alloc list=%p size=%u align=%u ptr=%p arenaBlocks=%zu",
                         self, sizeInBytes, alignment, mem, self->scratchArenaBlocks.size());
    }
    return mem;
}

void ScarlettCommandList::TraceIdentity(const char* event) const noexcept
{
    if (ShouldEmitHotDebugTrace() && IsTraceListIdentityEnabledFast()) {
        pc_compat::Trace("[pc_compat] Scarlett list identity %s list=%p vtable=%p native=%p rec=%llu",
                         event, this, stream.Prefix().vtable, desktop.Get(), recordingGeneration);
    }
}

void LogComputeBufferAliasFailure(
    const ScarlettCommandList& list, HRESULT hr, const ComputeBufferAliasFailure& failure,
    const std::array<unsigned char, 16>& shaderHash, size_t writerCount,
    bool opaque, bool unscanned, bool unresolved, const char* coverageDetails) noexcept
{
    static std::atomic<UINT> logCount{0u};
    if (logCount.fetch_add(1u, std::memory_order_relaxed) >= 32u) return;

    constexpr char kHex[] = "0123456789abcdef";
    char hash[33]{};
    for (size_t i = 0u; i < shaderHash.size(); ++i) {
        hash[2u * i] = kHex[shaderHash[i] >> 4u];
        hash[2u * i + 1u] = kHex[shaderHash[i] & 0xfu];
    }

    const auto lookup = [&](ID3D12Resource* resource) noexcept {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (resource && list.resourceRegistry) {
            (void)list.resourceRegistry->TryPeekByNativeMetadata(resource, meta);
        }
        return meta;
    };
    const auto writer = lookup(failure.writer.resource);
    const auto peer = lookup(failure.peer.resource);
    const auto nativeLayout = [](ID3D12Resource* resource) noexcept {
        D3D12_HEAP_PROPERTIES heap{};
        if (!resource) return std::pair{D3D12_RESOURCE_DESC{}, heap};
        resource->GetHeapProperties(&heap, nullptr);
        return std::pair{resource->GetDesc(), heap};
    };
    const auto [writerDesc, writerHeap] = nativeLayout(failure.writer.resource);
    const auto [peerDesc, peerHeap] = nativeLayout(failure.peer.resource);
    // A failing copy intersection alone does not establish a full backing projection.
    const auto hasStandaloneLayout = [](ID3D12Resource* resource) noexcept {
        return resource && pc_compat::GetStandaloneWritableBufferLayout(*resource);
    };
    const auto hasFamilyLayout = [](ID3D12Resource* resource) noexcept {
        return resource && pc_compat::GetWritableBufferBackingLayout(*resource);
    };
    char msg[1536]{};
    const int n = std::snprintf(msg, sizeof(msg),
        "[pc_compat][compute_uav_alias_failure] list=%p native=%p recGen=%llu cs=%s "
        "hr=0x%08lX reason=%s writers=%zu opaque=%u unscanned=%u unresolved=%u "
        "writer(native=%p title=0x%llX token=%llu range=[0x%llX,0x%llX) shadow=%p) "
        "peer(native=%p title=0x%llX token=%llu range=[0x%llX,0x%llX) shadow=%p) "
        "writerLayout(width=0x%llX backing=0x%llX flags=0x%X heap=%u cpuPage=%u pool=%u standaloneLease=%u familyLease=%u projected=%u) "
        "peerLayout(width=0x%llX backing=0x%llX flags=0x%X heap=%u cpuPage=%u pool=%u standaloneLease=%u familyLease=%u projected=%u)%s\r\n",
        &list, list.desktop.Get(), list.recordingGeneration, hash, static_cast<DWORD>(hr),
        failure.reason ? failure.reason : "unknown", writerCount,
        static_cast<unsigned>(opaque), static_cast<unsigned>(unscanned), static_cast<unsigned>(unresolved),
        failure.writer.resource, writer.baseAddress, writer.token, failure.writer.begin, failure.writer.end,
        failure.writer.shadow, failure.peer.resource, peer.baseAddress, peer.token,
        failure.peer.begin, failure.peer.end, failure.peer.shadow,
        writerDesc.Width, writer.backingBytes, static_cast<UINT>(writerDesc.Flags), static_cast<UINT>(writerHeap.Type),
        static_cast<UINT>(writerHeap.CPUPageProperty), static_cast<UINT>(writerHeap.MemoryPoolPreference),
        static_cast<UINT>(hasStandaloneLayout(failure.writer.resource)),
        static_cast<UINT>(hasFamilyLayout(failure.writer.resource)), static_cast<UINT>(writer.isProjectedBuffer),
        peerDesc.Width, peer.backingBytes, static_cast<UINT>(peerDesc.Flags), static_cast<UINT>(peerHeap.Type),
        static_cast<UINT>(peerHeap.CPUPageProperty), static_cast<UINT>(peerHeap.MemoryPoolPreference),
        static_cast<UINT>(hasStandaloneLayout(failure.peer.resource)),
        static_cast<UINT>(hasFamilyLayout(failure.peer.resource)), static_cast<UINT>(peer.isProjectedBuffer),
        coverageDetails);
    AppendCloseFailLogLine(msg, n);
}

void ScarlettCommandList::RecordFailure(const char* opName, UINT slot, void* caller, HRESULT hr,
                                        UINT64 arg0, UINT64 arg1, UINT64 arg2) noexcept
{
    RecordFailure(opName, slot, caller, hr, arg0, arg1, arg2, nullptr);
}

void ScarlettCommandList::RecordFailure(const char* opName, UINT slot, void* caller, HRESULT hr,
                                        UINT64 arg0, UINT64 arg1, UINT64 arg2, const char* details) noexcept
{
    if (FAILED(hr) && SUCCEEDED(recordingStatus)) {
        recordingStatus = hr;
        cmdlist_telemetry::IncRecordingFailures(slot, hr);
        const UINT_PTR rva = ResolveCallerRva(caller);
        const char* const safeOp = (opName && opName[0] != '\0') ? opName : "unknown";
        sync_diag::Note(sync_diag::CommandListFailure, sync_diag::Ptr(this),
            sync_diag::Ptr(desktop.Get()), recordingGeneration, static_cast<UINT32>(hr), slot, rva);
        if (CommandListCoreSideState* const side = GetOrCreateSideState(this)) {
            std::snprintf(side->firstFailureOp, sizeof(side->firstFailureOp), "%s", safeOp);
            side->firstFailureSlot = slot;
            side->firstFailureRva = rva;
            side->firstFailureHr = hr;
        }
        static std::atomic<uint32_t> s_recFailLogCount{0u};
        const uint32_t failIdx = s_recFailLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (failIdx < 16u) {
            HRESULT removedReason = S_OK;
            ComPtr<ID3D12Device> dev;
            if (cachedDesktopDevice) {
                dev = cachedDesktopDevice;
            } else if (desktop) {
                static_cast<void>(desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf())));
            }
            if (dev) {
                removedReason = dev->GetDeviceRemovedReason();
            }
            const bool hasDetails = details && details[0] != '\0';
            char msg[512]{};
            const int n = std::snprintf(
                msg, sizeof(msg),
                "[pc_compat][record_failure] #%u tid=%lu op=%s slot=0x%X rva=0x%llX "
                "hr=0x%08lX devRemoved=0x%08lX list=%p recGen=%llu pso=%p "
                "args=0x%llX,0x%llX,0x%llX%s%s\r\n",
                static_cast<unsigned>(failIdx + 1u),
                static_cast<unsigned long>(GetCurrentThreadId()),
                safeOp, slot, static_cast<unsigned long long>(rva),
                static_cast<DWORD>(hr), static_cast<DWORD>(removedReason),
                static_cast<void*>(this), static_cast<unsigned long long>(recordingGeneration),
                graphicsPipelineIdentity,
                static_cast<unsigned long long>(arg0),
                static_cast<unsigned long long>(arg1),
                static_cast<unsigned long long>(arg2),
                hasDetails ? " " : "", hasDetails ? details : "");
            AppendCloseFailLogLine(msg, n);
        }
        if (ShouldEmitHotDebugTrace()) {
            pc_compat::Trace("[pc_compat] Scarlett recording first failure op=%s slot=0x%X list=%p rec=%llu "
                             "pso=%p rva=0x%llX args=0x%llX,0x%llX,0x%llX -> 0x%08lX",
                             safeOp, slot, this, recordingGeneration, graphicsPipelineIdentity,
                             static_cast<unsigned long long>(rva),
                             static_cast<unsigned long long>(arg0),
                             static_cast<unsigned long long>(arg1),
                             static_cast<unsigned long long>(arg2),
                             static_cast<DWORD>(hr));
        }
    }
}

HRESULT RetainExternalNativeCommandList(
    ScarlettCommandList* owner, ID3D12GraphicsCommandList** out) noexcept
{
    if (!owner) return E_FAIL;
    std::lock_guard submitLock(owner->translatedSubmitMutex);
    if (!owner->desktop) return E_FAIL;

    // The native list remains externally active until pass notification or
    // recording Reset/SealValuePrefix. Do not rotate it in the meantime.
    owner->desktopEverUnwrapped = true;
    owner->externalNativeUnwrapActive = true;
    owner->externalNativeUsedInRecording = true;
    if (!owner->closed) {
        FlushPendingBarriersIfAny(owner);
    }
    *out = owner->desktop.Get();
    (*out)->AddRef();
    return S_OK;
}

class ScarlettCommandListExternalPassNotifier final
    : public pc_compat::IScarlettExternalPassNotifier
    , public pc_compat::IScarlettExternalPassResourceScope
    , public pc_compat::IScarlettExternalRecordingLifetime
    , public pc_compat::IScarlettExternalPassContext {
public:
    explicit ScarlettCommandListExternalPassNotifier(ScarlettCommandList* owner) noexcept
        : owner_(owner)
    {
    }

    // Restoration records native work and is only valid on a live recording.
    ~ScarlettCommandListExternalPassNotifier() noexcept = default;

    void DiscardActiveScopeOnReset() noexcept
    {
        activeScope_.active = false;
        activeScope_.resources.clear();
        activeScope_.owner = nullptr;
        activeScope_.nativeList = nullptr;
    }

    HRESULT EndActiveScopeIfAny() noexcept
    {
        if (!activeScope_.active) {
            return S_OK;
        }
        const HRESULT hr = cmdlist_barrier_state::EndExternalPassResources(activeScope_);
        if (FAILED(hr) && owner_) {
            owner_->RecordFailure("ExternalPassCloseRestore", 0u, nullptr, hr);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override
    {
        return ScarlettCommandList::QueryInterface(owner_, riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return ScarlettCommandList::AddRef(owner_);
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        return ScarlettCommandList::Release(owner_);
    }

    HRESULT STDMETHODCALLTYPE AcquirePassView(pc_compat::ExternalPassCommandListView* out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = {};
        const HRESULT hr = RetainExternalNativeCommandList(owner_, &out->native);
        if (FAILED(hr)) return hr;
        out->notifier = this;
        out->resourceScope = this;
        out->recordingLifetime = this;
        return S_OK;
    }

    void STDMETHODCALLTYPE OnBeforeExternalNativeCompute() noexcept override
    {
        if (!owner_) {
            return;
        }
        // One entry point handles queued barriers and the compute reset/decay
        // boundary for both external dispatch and native HWRT operations.
        PrepareWorkAndMarkDirty(owner_, kDirtyCompute | kDirtyDrawOrIndirect | kDirtyTransfers);
    }

    void STDMETHODCALLTYPE OnAfterExternalNativeCompute() noexcept override
    {
        if (!owner_) {
            return;
        }
        if (activeScope_.active) {
            const HRESULT endHr = cmdlist_barrier_state::EndExternalPassResources(activeScope_);
            if (FAILED(endHr)) {
                owner_->RecordFailure("ExternalPassAfterComputeRestore", 0u, nullptr, endHr);
            }
        }
        owner_->externalNativeUnwrapActive = false;
        cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*owner_);
        owner_->desktopGfxCache.InvalidateAll();
        owner_->computeRecording.InvalidateDesktopPipeline();
        owner_->activeDesktopGraphicsRoot = nullptr;
        owner_->desktopGraphicsRootClobbered = true;
        if (owner_->activeDesktopDescriptorHeapCount > 0u && owner_->desktop) {
            owner_->desktop->SetDescriptorHeaps(
                owner_->activeDesktopDescriptorHeapCount,
                owner_->activeDesktopDescriptorHeaps.data());
        }
    }

    void STDMETHODCALLTYPE OnExternalUpscaleOutput(
        ID3D12Resource* colorIn,
        ID3D12Resource* outputOut,
        DXGI_FORMAT outputFmt,
        UINT outW,
        UINT outH,
        ID3D12Resource*) noexcept override
    {
        if (!owner_) {
            return;
        }
        // The external resource scope owns retention and publication of GPU writes.
        // This notification only publishes pass metadata and optional capture.
        if (owner_->activePassShared && outputOut) {
            const bool reactiveMask = outW == 0u && outH == 0u;
            if (!reactiveMask) {
                owner_->activePassShared->RecordExternalUpscaleOutput(colorIn, outputOut, outputFmt, outW, outH);
            }
            if (pc_compat::ScarlettPassProbeCapture::IsEnabled() &&
                owner_->desktop && !owner_->closed &&
                owner_->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                const auto frame = owner_->activePassShared->NextCaptureFrame();
                if (pc_compat::ScarlettPassProbeCapture::IsTarget3dFrame(frame.scene)) {
                    if (!pc_compat::ScarlettPassProbeCapture::WantsExternalTargets()) {
                        // Keep only the HDR close-probe identity; do not insert
                        // barriers, copies, or readback allocations for FSR.
                        if (!reactiveMask && colorIn) {
                            pc_compat::ScarlettPassProbeCapture::NoteExternalUpscaleInput(
                                owner_->desktop.Get(), frame, colorIn);
                        }
                        return;
                    }
                    ComPtr<ID3D12Device> devHold;
                    ID3D12Device* dev = owner_->cachedDesktopDevice.Get();
                    if (!dev && SUCCEEDED(owner_->desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
                        dev = devHold.Get();
                    }
                    std::array<cmdlist_barrier_state::ExternalPassResourceRequest, 2u> probeReqs{};
                    UINT probeReqCount = 0u;
                    if (colorIn) {
                        probeReqs[probeReqCount++] = {
                            colorIn, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON, false};
                    }
                    if (outputOut && outputOut != colorIn) {
                        probeReqs[probeReqCount++] = {
                            outputOut, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON, false};
                    }
                    cmdlist_barrier_state::ExternalPassStateScope probeScope{};
                    const bool probeBracketed = (probeReqCount > 0u) &&
                        SUCCEEDED(cmdlist_barrier_state::BeginExternalPassResources(
                            *owner_,
                            std::span<const cmdlist_barrier_state::ExternalPassResourceRequest>(
                                probeReqs.data(), probeReqCount),
                            probeScope));
                    if (probeBracketed) {
                        if (auto probeLease = pc_compat::ScarlettPassProbeCapture::TryRecordExternalUpscale(
                                dev, owner_->desktop.Get(), frame, colorIn, outputOut, outputFmt, reactiveMask)) {
                            try {
                                owner_->gbufferDrawBeforeLeases.push_back(std::move(probeLease));
                            } catch (...) {
                            }
                        }
                        const HRESULT endHr = cmdlist_barrier_state::EndExternalPassResources(probeScope);
                        if (FAILED(endHr)) {
                            owner_->RecordFailure("ExternalPassProbeRestore", 0u, nullptr, endHr);
                        }
                    }
                }
            }
        }
    }

    BOOL STDMETHODCALLTYPE UsesCommonRestingResourceState() const noexcept override
    {
        return TRUE;
    }

    HRESULT STDMETHODCALLTYPE QueryResourceHostState(
        ID3D12Resource* resource,
        UINT subresource,
        D3D12_RESOURCE_STATES callerDeclaredState,
        D3D12_RESOURCE_STATES* outHostState) const noexcept override
    {
        if (!owner_ || !resource || !outHostState) {
            return E_INVALIDARG;
        }
        const auto q = cmdlist_barrier_state::QueryResourceHostState(
            *owner_, resource, subresource, callerDeclaredState);
        *outHostState = q.state;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE BeginExternalPassResources(
        UINT count,
        const pc_compat::ExternalPassResourceBinding* bindings) noexcept override
    {
        if (!owner_ || !owner_->desktop || owner_->closed) {
            return E_INVALIDARG;
        }
        if (count > 0u && !bindings) {
            return E_INVALIDARG;
        }
        if (activeScope_.active) {
            const HRESULT prevEndHr = cmdlist_barrier_state::EndExternalPassResources(activeScope_);
            if (FAILED(prevEndHr)) {
                owner_->RecordFailure("ExternalPassPriorScopeRestore", 0u, nullptr, prevEndHr);
                return prevEndHr;
            }
        }
        if (count == 0u) {
            return S_OK;
        }
        std::array<cmdlist_barrier_state::ExternalPassResourceRequest, 16u> stackReqs{};
        std::vector<cmdlist_barrier_state::ExternalPassResourceRequest> heapReqs;
        cmdlist_barrier_state::ExternalPassResourceRequest* reqData = stackReqs.data();
        if (count > stackReqs.size()) {
            try {
                heapReqs.resize(count);
            } catch (...) {
                return E_OUTOFMEMORY;
            }
            reqData = heapReqs.data();
        }
        for (UINT i = 0u; i < count; ++i) {
            reqData[i].resource = bindings[i].resource;
            reqData[i].subresource = bindings[i].subresource;
            reqData[i].requiredState = bindings[i].requiredState;
            reqData[i].callerDeclaredState = bindings[i].callerDeclaredState;
            reqData[i].isWrite = (bindings[i].isWrite != FALSE);
        }
        return cmdlist_barrier_state::BeginExternalPassResources(
            *owner_,
            std::span<const cmdlist_barrier_state::ExternalPassResourceRequest>(reqData, count),
            activeScope_);
    }

    HRESULT STDMETHODCALLTYPE EndExternalPassResources() noexcept override
    {
        if (!activeScope_.active) {
            return S_OK;
        }
        const HRESULT hr = cmdlist_barrier_state::EndExternalPassResources(activeScope_);
        if (FAILED(hr) && owner_) {
            owner_->RecordFailure("ExternalPassEndRestore", 0u, nullptr, hr);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE RetainExternalRecordingObject(IUnknown* object) noexcept override
    {
        if (!object || !owner_ || !owner_->desktop || owner_->closed) {
            return E_INVALIDARG;
        }
        if (FAILED(owner_->recordingStatus)) {
            return owner_->recordingStatus;
        }
        // The compute recording transfers these references to sealed segments
        // and includes them in every submission's fence-backed keep-alive.
        return owner_->computeRecording.RetainExternalObject(object) ? S_OK : E_OUTOFMEMORY;
    }

private:
    ScarlettCommandList* owner_ = nullptr;
    cmdlist_barrier_state::ExternalPassStateScope activeScope_{};
};

void DestroyExternalPassNotifier(pc_compat::IScarlettExternalPassNotifier* notifier) noexcept
{
    delete static_cast<ScarlettCommandListExternalPassNotifier*>(notifier);
}

void SwapAndReleaseClosedListLeases(
    SRWLOCK* tokenLock,
    bool* active,
    void** listPtr,
    void** sidePtr,
    std::uint64_t generation,
    std::uint64_t* outReclaimedLeases) noexcept
{
    std::vector<ComPtr<pc_compat::ScarlettDescriptorBridge::DynamicTableLease>> releasedLeases;
    std::vector<ComPtr<IUnknown>> releasedPrefixes;
    std::vector<ComPtr<IUnknown>> releasedClearLeases;
    std::vector<ComPtr<ID3D12Resource>> releasedTransfers;
    std::vector<ComPtr<ID3D12Resource>> releasedClearResources;
    std::vector<ComPtr<IUnknown>> releasedComputeObjects;
    std::vector<pc_compat::scarlett_pipeline::MappedVertexUploadChunk> releasedVbChunks;
    {
        AcquireSRWLockExclusive(tokenLock);
        auto* const self = static_cast<ScarlettCommandList*>(*listPtr);
        auto* const side = static_cast<CommandListCoreSideState*>(*sidePtr);
        if (*active && self && self->closed && self->recordingGeneration == generation) {
            self->DetachDynamicTableLeases(releasedLeases);
            releasedPrefixes.swap(self->recordingPrefixes);
            self->DetachTransferResources(releasedTransfers);
            releasedClearResources.swap(self->clearResources);
            self->computeRecording.DetachRetainedObjects(releasedComputeObjects);
            self->vertexBufferStaging.DetachRecycledChunks(releasedVbChunks);
            if (side) {
                releasedClearLeases.swap(side->retainedClearLeases);
            }
        }
        *active = false;
        *listPtr = nullptr;
        *sidePtr = nullptr;
        ReleaseSRWLockExclusive(tokenLock);
    }
    const std::uint64_t reclaimedCount = static_cast<std::uint64_t>(
        releasedLeases.size() + releasedPrefixes.size() +
        releasedClearLeases.size() + releasedTransfers.size() +
        releasedClearResources.size() + releasedComputeObjects.size() +
        releasedVbChunks.size());
    pc_compat::scarlett_pipeline::VertexBufferStagingPool::ReleaseDetachedChunks(releasedVbChunks);
    if (outReclaimedLeases) {
        *outReclaimedLeases = reclaimedCount;
    }
}

bool IsScarlettStandardCommandListIid(REFIID iid) noexcept
{
    return IsEqualIID(iid, __uuidof(IUnknown)) ||
        IsEqualIID(iid, __uuidof(ID3D12Object)) ||
        IsEqualIID(iid, __uuidof(ID3D12DeviceChild)) ||
        IsEqualIID(iid, __uuidof(ID3D12CommandList)) ||
        IsEqualIID(iid, __uuidof(ID3D12GraphicsCommandList)) ||
        IsEqualIID(iid, kScarlettGraphicsCommandListIid);
}

HRESULT STDMETHODCALLTYPE ScarlettCommandList::QueryInterface(void* list, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    const auto self = static_cast<ScarlettCommandList*>(list);
    if (IsEqualIID(iid, pc_compat::kScarlettNativeCommandListUnwrapIid)) {
        ID3D12GraphicsCommandList* native = nullptr;
        const HRESULT hr = RetainExternalNativeCommandList(self, &native);
        *out = native;
        return hr;
    }
    const bool passContext = IsEqualIID(iid, pc_compat::kScarlettExternalPassContextIid);
    if (passContext ||
        IsEqualIID(iid, pc_compat::kScarlettExternalPassNotifierIid) ||
        IsEqualIID(iid, pc_compat::kScarlettExternalPassResourceScopeIid) ||
        IsEqualIID(iid, pc_compat::kScarlettExternalRecordingLifetimeIid)) {
        if (!self) {
            return E_FAIL;
        }
        if (!self->externalPassNotifier) {
            self->externalPassNotifier = std::unique_ptr<
                pc_compat::IScarlettExternalPassNotifier,
                ScarlettCommandList::ExternalPassNotifierDeleter>(
                new (std::nothrow) ScarlettCommandListExternalPassNotifier(self),
                &DestroyExternalPassNotifier);
            if (!self->externalPassNotifier) {
                return E_OUTOFMEMORY;
            }
        }
        auto* const concrete =
            static_cast<ScarlettCommandListExternalPassNotifier*>(self->externalPassNotifier.get());
        AddRef(list);
        if (passContext) {
            *out = static_cast<pc_compat::IScarlettExternalPassContext*>(concrete);
        } else if (IsEqualIID(iid, pc_compat::kScarlettExternalPassResourceScopeIid)) {
            *out = static_cast<pc_compat::IScarlettExternalPassResourceScope*>(concrete);
        } else if (IsEqualIID(iid, pc_compat::kScarlettExternalRecordingLifetimeIid)) {
            *out = static_cast<pc_compat::IScarlettExternalRecordingLifetime*>(concrete);
        } else {
            *out = static_cast<pc_compat::IScarlettExternalPassNotifier*>(concrete);
        }
        return S_OK;
    }
    const bool supportsIid = self->standardView
        ? IsScarlettStandardCommandListIid(iid)
        : IsEqualIID(iid, __uuidof(IUnknown)) ||
          IsEqualIID(iid, self->poolView ? __uuidof(ID3D12GraphicsCommandList) : kScarlettGraphicsCommandListIid);
    if (!supportsIid) {
        return E_NOINTERFACE;
    }
    AddRef(list);
    *out = list;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettCommandList::AddRef(void* list)
{
    return static_cast<ScarlettCommandList*>(list)->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::atomic<int> ScarlettCommandList::s_dynamicTableLeaseAppendFailureCountdownForTest{-1};

void ScarlettCommandList::ArmDynamicTableLeaseAppendFailureForTest(int countdown) noexcept
{
    s_dynamicTableLeaseAppendFailureCountdownForTest.store(
        countdown >= 0 ? countdown : -1, std::memory_order_relaxed);
}

bool ScarlettCommandList::ConsumeDynamicTableLeaseAppendFailureForTest() noexcept
{
    int cur = s_dynamicTableLeaseAppendFailureCountdownForTest.load(std::memory_order_relaxed);
    while (cur >= 0) {
        if (cur == 0) {
            s_dynamicTableLeaseAppendFailureCountdownForTest.store(-1, std::memory_order_relaxed);
            return true;
        }
        if (s_dynamicTableLeaseAppendFailureCountdownForTest.compare_exchange_weak(
                cur, cur - 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
            return false;
        }
    }
    return false;
}

ULONG STDMETHODCALLTYPE ScarlettCommandList::Release(void* list)
{
    const auto self = static_cast<ScarlettCommandList*>(list);
    const ULONG remaining = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (!remaining) {
        // Queued packets retain the list and its recording owner. The last
        // reference therefore cannot disappear while a recording is held.
        self->TraceIdentity("release");
        // An abandoned recording drops its external scope snapshots, never restores them.
        self->externalPassNotifier.reset();
        if (!self->closed && self->desktop) {
            // Discard only this abandoned recording's CPU copy journal.
            // Close's finalizer can append GPU work and must not run here.
            pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().OnCommandListClosing(
                self->desktop.Get(), self->recordingGeneration);
        }
        if (CommandListCoreSideState* const side = FindSideState(self)) {
            side->DetachAllocatorReclaimToken();
        }
        // Deferred UMA refs are keyed by this list. Submitted work already
        // collected its refs at submission time, and the final reference
        // cannot drop while a recording is held, so forgetting here cannot
        // discard pending submission content; it only stops authoritative
        // buckets outliving their owner list.
        ForgetUmaListRefs(self);
        DestroySideState(self);
        if (self->activePassShared &&
            self->activePassShared.use_count() > 1 &&
            self->cachedDesktopDevice) {
            const ActivePassSharedState* const session = self->activePassShared.get();
            ID3D12Device* const dev = self->cachedDesktopDevice.Get();
            auto& nativePool = GetNativeCommandListPool();
            if (self->nativeSpare.list && !self->nativeSpare.everUnwrapped) {
                const D3D12_COMMAND_LIST_TYPE spareType = self->nativeSpare.list->GetType();
                nativePool.Recycle(
                    session, dev, self->nativeNodeMask, spareType,
                    std::move(self->nativeSpare.list),
                    std::move(self->nativeSpare.fence),
                    std::exchange(self->nativeSpare.value, 0ull));
            }
            if (self->desktop && !self->desktopEverUnwrapped &&
                !self->externalNativeUnwrapActive &&
                self->closed && SUCCEEDED(self->recordingStatus)) {
                const D3D12_COMMAND_LIST_TYPE mainType = self->desktop->GetType();
                nativePool.Recycle(
                    session, dev, self->nativeNodeMask, mainType,
                    std::move(self->desktop),
                    std::move(self->translatedSubmitFence),
                    std::exchange(self->translatedSubmitValue, 0ull));
            }
        }
        delete self;
    }
    return remaining;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandList::Close(void* list)
{
    const auto self = static_cast<ScarlettCommandList*>(list);
    if (self->closed) {
        return E_FAIL;
    }
    CommandListCoreSideState* side = FindSideState(self);
    if (side && side->depthTwinPipelineStatisticsConflict) {
        self->RecordFailure("D24DepthTwinPipelineStatistics", 0u, nullptr, DXGI_ERROR_UNSUPPORTED);
    }
    const uint32_t dirty = side ? side->dirtyFlags : 0u;
    auto& phase = GetPhaseProfileCounters();
    const bool phaseProfile = IsPhaseProfileEnabledFast();
    const bool mayHaveIa = (dirty & kDirtyIa) != 0u;
    const bool hasVbRegions = mayHaveIa && !self->vertexBufferStaging.regions.empty();
    const bool hasVbRefreshWork = hasVbRegions && HasAnyVbCloseRefreshNeeded(self);

    phase.unconditionalWorkHeartbeat.fetch_add(1ull, std::memory_order_relaxed);
    if (phaseProfile) {
        phase.closeCount.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (hasVbRefreshWork) {
        const UINT64 tRefreshStart = phaseProfile ? QueryPerfNow() : 0ull;
        self->vertexBufferStaging.RefreshBeforeClose();
        if (phaseProfile) {
            const UINT64 tRefreshEnd = QueryPerfNow();
            if (tRefreshEnd >= tRefreshStart) {
                phase.closeRefreshTicks.fetch_add(tRefreshEnd - tRefreshStart, std::memory_order_relaxed);
            }
        }
    }
    if (mayHaveIa) {
        if (hasVbRegions) {
            self->vertexBufferStaging.regions.clear();
        }
        if ((!side || !side->sealingValuePrefix) &&
            (self->vertexBufferStaging.pendingVbValidMask != 0u ||
            self->vertexBufferStaging.pendingVbDirtyMask != 0u ||
            self->vertexBufferStaging.hasPendingIb ||
            self->vertexBufferStaging.pendingIbDirty ||
            self->vertexBufferStaging.pendingIbUnbindRequested)) {
            self->vertexBufferStaging.ClearPendingIaState();
        }
    }
    // Flush any pending barriers (either recorded earlier or enqueued by G-Buffer flushing) before native Close().
    if (!side && g_listsWithPendingBarriers.load(std::memory_order_relaxed) != 0u) {
        side = FindSideState(self);
    }
    if (side && (side->pendingBarrierCount > 0u || side->pendingRegistered)) {
        FlushPendingBarriersLocked(self, *side);
    }
    if (self->externalPassNotifier) {
        static_cast<ScarlettCommandListExternalPassNotifier*>(
            self->externalPassNotifier.get())->EndActiveScopeIfAny();
    }
    self->FinalizeTranslatedIndirectScratch(); // Also restores managed textures before Close.
    if (self->gbufferCaptureDraws != 0u) {
        using Capture = pc_compat::ScarlettGbufferCapture;
        const auto frame = self->activePassShared
            ? self->activePassShared->NextCaptureFrame() : pc_compat::ScarlettCaptureFrame{};
        if (frame != self->gbufferCaptureFrame) {
            if (Capture::Counts(self->gbufferCaptureFrame.scene).changedFrame.fetch_add(
                    1u, std::memory_order_relaxed) < Capture::kMaxSnapshots) {
                pc_compat::present_capture_detail::WriteCaptureEvent(Capture::OutputDir(), self->gbufferCaptureFrame.scene,
                    "gbuffer-close present=%llu reason=frame-changed close-scene=%u close-present=%llu",
                    self->gbufferCaptureFrame.present, frame.scene, frame.present);
            }
        } else if (!self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
                   FAILED(self->recordingStatus)) {
            ++Capture::Counts(frame.scene).invalidList;
        } else {
            ComPtr<ID3D12Device> devHold;
            ID3D12Device* dev = self->cachedDesktopDevice.Get();
            if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
                dev = devHold.Get();
            }
            self->gbufferCaptureLease = Capture::TryRecordOnClose(
                dev, self->desktop.Get(), frame, self->bindingIdentity, self->recordingGeneration,
                self->gbufferCaptureDraws, self->gbufferCaptureRtCount,
                self->gbufferCaptureRt0.Get(), self->gbufferCaptureRt0Format,
                self->gbufferCaptureRt1.Get(), self->gbufferCaptureRt1Format,
                self->gbufferCaptureDsv.Get(), self->gbufferCaptureDsvView);
            if (self->gbufferCaptureLease) {
                const bool retainedRt0 = !self->gbufferCaptureRt0.Get() ||
                    RetainTransferResourceDedup(*self, self->gbufferCaptureRt0.Get());
                const bool retainedRt1 = !self->gbufferCaptureRt1.Get() ||
                    RetainTransferResourceDedup(*self, self->gbufferCaptureRt1.Get());
                const bool retainedDsv = !self->gbufferCaptureDsv.Get() ||
                    RetainTransferResourceDedup(*self, self->gbufferCaptureDsv.Get());
                if (!retainedRt0 || !retainedRt1 || !retainedDsv) {
                    self->RecordFailure("Close", 0u, nullptr, E_OUTOFMEMORY);
                }
            }
        }
    }
    if (pc_compat::ScarlettPassProbeCapture::IsEnabled() &&
        self->activePassShared && self->desktop &&
        self->desktop->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT &&
        SUCCEEDED(self->recordingStatus)) {
        const auto probeFrame = self->activePassShared->NextCaptureFrame();
        if (pc_compat::ScarlettPassProbeCapture::IsTarget3dFrame(probeFrame.scene)) {
            ID3D12Resource* probeRt0 = nullptr;
            DXGI_FORMAT probeRt0Fmt = DXGI_FORMAT_UNKNOWN;
            UINT probeColorSub = 0u; // The G-buffer selector accepts only base color views.
            ID3D12Resource* probeDsv = nullptr;
            DXGI_FORMAT probeDsvFmt = DXGI_FORMAT_UNKNOWN;
            UINT probeDepthSub = UINT_MAX;
            UINT probeDraws = 0u;
            UINT probeRtCount = 0u;
            // The draw-time GBuffer selection is only valid for the frame it
            // was selected in; across frames fall through to the current
            // Close attachments instead of relabeling the old selection.
            if (self->gbufferCaptureDraws != 0u && self->gbufferCaptureRt0 &&
                probeFrame == self->gbufferCaptureFrame) {
                probeRt0 = self->gbufferCaptureRt0.Get();
                probeRt0Fmt = self->gbufferCaptureRt0Format;
                probeDsv = self->gbufferCaptureDsv.Get();
                probeDsvFmt = self->gbufferCaptureDsvView.format;
                if (probeDsv) {
                    probeDepthSub = pc_compat::ScarlettGbufferCapture::DsvSubresource(
                        probeDsv->GetDesc(), self->gbufferCaptureDsvView, 0u);
                }
                probeDraws = self->gbufferCaptureDraws;
                probeRtCount = self->gbufferCaptureRtCount;
            } else if ((dirty & kDirtyDrawOrIndirect) != 0u &&
                       self->clearAttachments.count >= 1u &&
                       self->clearAttachments.color[0].resource) {
                const auto& view = self->clearAttachments.color[0];
                probeColorSub = pc_compat::ScarlettPassProbeCapture::CloseColorSubresource(
                    view.resource->GetDesc(), view.mipSlice, view.planeSlice, view.firstArraySlice, view.arraySize);
                if (probeColorSub != UINT_MAX) {
                    probeRt0 = view.resource.Get();
                    probeRt0Fmt = view.format;
                    probeDraws = 1u;
                    probeRtCount = self->clearAttachments.count;
                }
            }
            if (probeRt0) {
                ComPtr<ID3D12Device> devHold;
                ID3D12Device* dev = self->cachedDesktopDevice.Get();
                if (!dev && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
                    dev = devHold.Get();
                }
                if (auto probeLease = pc_compat::ScarlettPassProbeCapture::TryRecordClosePass(
                        dev, self->desktop.Get(), probeFrame, probeDraws, probeRtCount,
                        probeRt0, probeRt0Fmt, probeColorSub, probeDsv, probeDsvFmt, probeDepthSub)) {
                    try {
                        self->gbufferDrawBeforeLeases.push_back(std::move(probeLease));
                        const bool retainedRt0 =
                            RetainTransferResourceDedup(*self, probeRt0);
                        const bool retainedDsv = !probeDsv ||
                            RetainTransferResourceDedup(*self, probeDsv);
                        if (!retainedRt0 || !retainedDsv) {
                            self->RecordFailure("Close", 0u, nullptr, E_OUTOFMEMORY);
                        }
                    } catch (...) {
                        self->RecordFailure("Close", 0u, nullptr, E_OUTOFMEMORY);
                    }
                }
            }
        }
    }
    if (self->slotMemoryUsedInList && self->translatedPageDirectory && self->desktop &&
        SUCCEEDED(self->recordingStatus)) {
        const D3D12_COMMAND_LIST_TYPE listType = self->desktop->GetType();
        if (listType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
            listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            const UINT64 curFrame = self->activePassShared
                ? (self->activePassShared->frameIndex.load(std::memory_order_relaxed) + 1ull)
                : 0ull;
            static std::atomic<UINT64> s_lastFaultReadbackFrame{0ull};
            UINT64 prevFrame = s_lastFaultReadbackFrame.load(std::memory_order_relaxed);
            if (curFrame == 0ull || (prevFrame != curFrame &&
                s_lastFaultReadbackFrame.compare_exchange_strong(
                    prevFrame, curFrame, std::memory_order_acq_rel, std::memory_order_relaxed))) {
                pc_compat::gpu_pass_profiler::NoteScope(
                    self->gpuPassProfileLease.Get(), self->desktop.Get(),
                    pc_compat::gpu_pass_profiler::PassKind::SlotUpload);
                D3D12_RESOURCE_STATES faultState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                (void)self->translatedPageDirectory->RecordFaultReadbackAndClear(
                    self->desktop.Get(), &faultState);
            }
        }
        // Keep the usage bit through Close and submission; Reset clears it.
    }
    if (self->gpuPassProfileLease && SUCCEEDED(self->recordingStatus)) {
        pc_compat::gpu_pass_profiler::ResolveLease(self->gpuPassProfileLease.Get(), self->desktop.Get());
    }
    if (side && side->activeQueryPool && side->activeQuerySlot != UINT32_MAX &&
        !side->activeQueryResolved && SUCCEEDED(self->recordingStatus)) {
        const bool hasWork = (dirty & kDirtyDrawOrIndirect) != 0u;
        const bool is3dList =
            hasWork && self->activePassShared &&
            self->activePassShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) > 0u;
        if (is3dList) {
            const CmdListGpuActivePool* pool = side->activeQueryPool;
            if (!pool->failed && pool->queryHeap && pool->readback) {
                const UINT baseQuery = side->activeQuerySlot * 2u;
                self->desktop->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, baseQuery + 1u);
                self->desktop->ResolveQueryData(
                    pool->queryHeap.Get(),
                    D3D12_QUERY_TYPE_TIMESTAMP,
                    baseQuery,
                    2u,
                    pool->readback.Get(),
                    static_cast<UINT64>(baseQuery) * sizeof(UINT64));
                side->activeQueryResolved = true;
                if (side->activeQueryLease) {
                    static_cast<CmdListGpuActiveLease*>(side->activeQueryLease.Get())->resolved = true;
                }
            }
        }
    }
    if (HasJoinedWritableBufferLayouts() && SUCCEEDED(self->recordingStatus)) {
        try {
            // Snapshot joined windows used by this recording before title
            // releases can remove them from the backing's live index.
            std::vector<IUnknown*> objects;
            for (const auto& resource : self->transferResources) objects.push_back(resource.Get());
            for (const auto& resource : self->clearResources) objects.push_back(resource.Get());
            self->vertexBufferStaging.AppendSubmissionObjects(objects);
            self->graphicsRecording.AppendSubmissionObjects(objects);
            self->computeRecording.AppendSubmissionObjects(objects);
            AppendRecordedSideSubmissionObjects(self, objects);
            if (self->dynamicTableLeasesGeneration == self->recordingGeneration) {
                // Producers hold each lease uniquely (all writes go through
                // the AppendDynamicTableLease* entrances), so no dedup set
                // is needed before appending retained resources.
                for (const auto& table : self->dynamicTableLeases) {
                    if (!table) {
                        continue;
                    }
                    table->AppendRetainedResources(objects);
                }
            }
            AppendWritableBufferBackingLayouts(objects, self->recordedJoinedLayouts, /*joinedOnly=*/true);
        } catch (const std::bad_alloc&) {
            self->RecordFailure("JoinLayoutOnClose", 0u, nullptr, E_OUTOFMEMORY);
        } catch (const std::length_error&) {
            self->RecordFailure("JoinLayoutOnClose", 0u, nullptr, E_OUTOFMEMORY);
        }
    }
    HRESULT hr = S_OK;
    bool keptNativeOpen = false;
    // Standard recordings submit API state directly to the native list, including
    // state-only calls that do not update the translated recorder's dirty flags.
    if (!self->standardView &&
        self->recordingGeneration == 1u &&
        SUCCEEDED(self->recordingStatus) &&
        dirty == 0u &&
        self->desktop != nullptr &&
        self->allocator != nullptr &&
        !self->timestamps.HasTimestamps() &&
        self->recentOpTotal == 0u &&
        self->activeDesktopDescriptorHeapCount == 0u &&
        self->graphicsPipelineIdentity == nullptr &&
        self->lastBoundTitleRoot == nullptr &&
        self->boundDescriptorHeaps.empty() &&
        self->transferResources.empty() &&
        self->clearResources.empty() &&
        self->deferredCompletionWrites.empty() &&
        !self->viewportStateSet &&
        !self->scissorStateSet &&
        self->topology == D3D_PRIMITIVE_TOPOLOGY_UNDEFINED &&
        !self->lastPipelineWasCompute &&
        !self->gpuPassProfileLease &&
        !self->gbufferCaptureLease &&
        self->gbufferDrawBeforeLeases.empty() &&
        (!side || (side->pendingBarrierCount == 0u && !side->pendingRegistered &&
                   !side->activeQueryResolved && side->activeQuerySlot == UINT32_MAX))) {
        std::span<const std::uint32_t> emptyPackets;
        if (self->stream.Recorded(emptyPackets) && emptyPackets.empty()) {
            CommandListCoreSideState* const openSide = side ? side : GetOrCreateSideState(self);
            if (openSide) {
                const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, *openSide);
                pc_compat::ScarlettCommandAllocator::NoteCommandListType(self->allocator.Get(), listType);
                ID3D12CommandAllocator* const nativeAlloc =
                    pc_compat::ScarlettCommandAllocator::Unwrap(self->allocator.Get());
                if (nativeAlloc) {
                    try {
                        auto token = std::make_shared<pc_compat::ScarlettDeferredOpenToken>();
                        token->nativeList = self->desktop;
                        token->nativeAllocator = nativeAlloc;
                        token->open = true;
                        if (pc_compat::ScarlettCommandAllocator::TryRegisterDeferredOpen(self->allocator.Get(), token)) {
                            openSide->SetDeferredOpenToken(std::move(token));
                            keptNativeOpen = true;
                            g_openListOptTelemetry.keptOpen.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    } catch (...) {
                        keptNativeOpen = false;
                    }
                }
            }
        }
    }
    if (keptNativeOpen) {
        hr = S_OK;
    } else if (phaseProfile) {
        const UINT64 tCloseStart = QueryPerfNow();
        hr = self->desktop->Close();
        const UINT64 tCloseEnd = QueryPerfNow();
        if (tCloseEnd >= tCloseStart) {
            phase.closeNativeTicks.fetch_add(tCloseEnd - tCloseStart, std::memory_order_relaxed);
        }
    } else {
        hr = self->desktop->Close();
    }
    self->closed = SUCCEEDED(hr);
    if (self->closed) {
        NoteHeldQueueProgress();
        if (keptNativeOpen && !self->vertexBufferStaging.recycledChunks.empty()) {
            self->vertexBufferStaging.NoteUnusedReset(/*allowKeepWarm=*/true);
        }
        const bool hasRetainedLeases =
            !self->dynamicTableLeases.empty() ||
            !self->recordingPrefixes.empty() ||
            !self->transferResources.empty() ||
            !self->clearResources.empty() ||
            self->computeRecording.HasRetainedObjects() ||
            !self->vertexBufferStaging.recycledChunks.empty() ||
            (side && !side->retainedClearLeases.empty());
        if (hasRetainedLeases && self->allocator && (!side || !side->sealingValuePrefix)) {
            CommandListCoreSideState* const reclaimSide = side ? side : GetOrCreateSideState(self);
            if (reclaimSide) {
                try {
                    auto token = std::make_shared<pc_compat::ScarlettAllocatorReclaimToken>();
                    token->list = self;
                    token->side = reclaimSide;
                    token->generation = self->recordingGeneration;
                    token->swapAndReleaseFn.store(
                        &SwapAndReleaseClosedListLeases, std::memory_order_release);
                    token->active = true;
                    if (pc_compat::ScarlettCommandAllocator::TryRegisterLeaseReclaim(self->allocator.Get(), token)) {
                        reclaimSide->SetAllocatorReclaimToken(std::move(token));
                    }
                } catch (...) {
                }
            }
        }
    }
    if (FAILED(hr) || FAILED(self->recordingStatus)) {
        static std::atomic<uint32_t> s_closeFailLogCount{0u};
        const uint32_t failIdx = s_closeFailLogCount.fetch_add(1u, std::memory_order_relaxed);
        if (failIdx < 8u) {
            HRESULT removedReason = S_OK;
            ComPtr<ID3D12Device> dev;
            if (self->cachedDesktopDevice) {
                dev = self->cachedDesktopDevice;
            } else if (self->desktop) {
                static_cast<void>(self->desktop->GetDevice(IID_PPV_ARGS(dev.GetAddressOf())));
            }
            if (dev) {
                removedReason = dev->GetDeviceRemovedReason();
            }
            MEMORYSTATUSEX mem{};
            mem.dwLength = sizeof(mem);
            const BOOL memOk = GlobalMemoryStatusEx(&mem);
            const double availPhysMB = memOk ? (static_cast<double>(mem.ullAvailPhys) / (1024.0 * 1024.0)) : -1.0;
            const double availPageMB = memOk ? (static_cast<double>(mem.ullAvailPageFile) / (1024.0 * 1024.0)) : -1.0;
            const double totalPageMB = memOk ? (static_cast<double>(mem.ullTotalPageFile) / (1024.0 * 1024.0)) : -1.0;
            double cardTrackedMB = -1.0;
            double dedicatedMB = -1.0;
            double pcTrackedMB = -1.0;
            double srvTexMB = -1.0;
            double umaL1MB = -1.0;
            double stagingMB = -1.0;
            if (auto account = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount()) {
                const auto snap = account->SnapshotStats();
                cardTrackedMB = static_cast<double>(snap.totalCardTrackedBytes) / (1024.0 * 1024.0);
                dedicatedMB = static_cast<double>(snap.dedicatedBytes) / (1024.0 * 1024.0);
                pcTrackedMB = static_cast<double>(snap.totalPcTrackedBytes) / (1024.0 * 1024.0);
                srvTexMB = static_cast<double>(snap.liveSrvTexL1Bytes) / (1024.0 * 1024.0);
                umaL1MB = static_cast<double>(snap.liveUmaL1Bytes) / (1024.0 * 1024.0);
                stagingMB = static_cast<double>(snap.liveStagingL0Bytes) / (1024.0 * 1024.0);
            }
            const char* const firstFailOp =
                (side && side->firstFailureOp[0] != '\0') ? side->firstFailureOp : "none";
            const UINT firstFailSlot = side ? side->firstFailureSlot : 0u;
            const UINT_PTR firstFailRva = side ? side->firstFailureRva : 0u;
            const HRESULT firstFailHr = side ? side->firstFailureHr : S_OK;
            char msg[1024]{};
            const int n = std::snprintf(
                msg, sizeof(msg),
                "[pc_compat][close_failure] #%u tid=%lu list=%p hr=0x%08lX recStatus=0x%08lX "
                "devRemoved=0x%08lX firstFail=%s@0x%X(rva=0x%llX,hr=0x%08lX) "
                "recGen=%llu "
                "cardTracked=%.1f/%.1fMB pcTracked=%.1fMB srvTex=%.1fMB umaL1=%.1fMB stg=%.1fMB "
                "availPhys=%.0fMB availPage=%.0f/%.0fMB\r\n",
                static_cast<unsigned>(failIdx + 1u), static_cast<unsigned long>(GetCurrentThreadId()),
                static_cast<void*>(self), static_cast<DWORD>(hr), static_cast<DWORD>(self->recordingStatus),
                static_cast<DWORD>(removedReason),
                firstFailOp, firstFailSlot, static_cast<unsigned long long>(firstFailRva),
                static_cast<DWORD>(firstFailHr),
                static_cast<unsigned long long>(self->recordingGeneration),
                cardTrackedMB, dedicatedMB, pcTrackedMB, srvTexMB, umaL1MB, stagingMB,
                availPhysMB, availPageMB, totalPageMB);
            AppendCloseFailLogLine(msg, n);
            if (dev && FAILED(removedReason)) {
                DumpDeviceRemovedForensics(dev.Get(), "cmdlist_close_failure");
            }
        }
    }
    cmdlist_telemetry::OnClose(self->activePassShared.get(), FAILED(hr) || FAILED(self->recordingStatus));
    const bool emitHotTrace = ShouldEmitHotDebugTrace();
    if (emitHotTrace) {
        static std::atomic<uint64_t> s_closeTrace{0};
        if (pc_compat::ShouldSampleHotTrace(s_closeTrace, FAILED(hr) || FAILED(self->recordingStatus))) {
            pc_compat::Trace("[pc_compat] Scarlett native Close list=%p native=%p rec=%llu hr=0x%08lX recording=0x%08lX",
                self, self->desktop.Get(), self->recordingGeneration,
                static_cast<DWORD>(hr), static_cast<DWORD>(self->recordingStatus));
        }
    }
    if (phaseProfile && emitHotTrace) {
        static std::atomic<UINT64> s_phaseTraceCount{0};
        UINT64 sample = 0;
        if (ShouldSampleTrace(s_phaseTraceCount, sample)) {
            const double msPerTick = 1000.0 / static_cast<double>(QueryPerfFreqCached());
            pc_compat::Trace(
                "[pc_compat][phase_profile] closes=%llu refresh=%.2fms nativeClose=%.2fms "
                "computeDispatches=%llu compute=%.2fms (sample=%llu)",
                static_cast<unsigned long long>(phase.closeCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.closeRefreshTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<double>(phase.closeNativeTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.computeDispatchCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.computeDispatchTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(sample));
            const auto& fenceProf = pc_compat::GetScarlettFenceWaitProfile();
            pc_compat::Trace(
                "[pc_compat][phase_profile_ext] cbvStage=%llu(%.2fms) srvWrite=%llu(%.2fms) "
                "copyDesc=%llu(%.2fms) execLists=%llu(%.2fms) fenceWait=%llu/%llu(%.2fms) (sample=%llu)",
                static_cast<unsigned long long>(phase.cbvStageCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.cbvStageTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.srvWriteCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.srvWriteTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.copyDescCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.copyDescTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(phase.execListsCount.load(std::memory_order_relaxed)),
                static_cast<double>(phase.execListsTicks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(fenceProf.callCount.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(fenceProf.nullEventCount.load(std::memory_order_relaxed)),
                static_cast<double>(fenceProf.ticks.load(std::memory_order_relaxed)) * msPerTick,
                static_cast<unsigned long long>(sample));
        }
    }
    if (emitHotTrace && IsTraceListIdentityEnabledFast()) {
        self->TraceIdentity("close");
    }
    if (FAILED(self->recordingStatus)) {
        if (emitHotTrace) {
            pc_compat::Trace("[pc_compat] Scarlett command list Close -> 0x%08lX after unsupported recording",
                             static_cast<DWORD>(self->recordingStatus));
        }
        return self->recordingStatus;
    }
    return hr;
}

namespace {

// Official GDKX 261000 D3D12XBOX_COMMAND_LIST_RESET_FLAGS bit values (d3d12_xs.h).
constexpr UINT kScarlettResetFlagMinimalState = 1u;
constexpr UINT kScarlettResetFlagDontSyncOnClear = 2u;
constexpr UINT kScarlettResetFlagDontSyncOnCopy = 4u;
constexpr UINT kScarlettResetFlagForceHighPrecisionGuardband = 8u;
// Flags 1/2/4 only relax reset/sync work, so accepting and ignoring them is a
// safe superset. Flag 8 requests higher guardband precision, which desktop
// D3D12 cannot express; it is excluded from the known mask so ResetX fails
// visibly instead of silently lowering precision.
constexpr UINT kScarlettResetFlagsKnownMask =
    kScarlettResetFlagMinimalState |
    kScarlettResetFlagDontSyncOnClear |
    kScarlettResetFlagDontSyncOnCopy;

bool UsesNativeOnlyStandardRecording(const ScarlettCommandList* self) noexcept
{
    return self != nullptr && self->standardView && !self->pipelineRegistry && !self->computeRegistry;
}

ID3D12PipelineState* UnwrapCommandListPipelineState(ID3D12PipelineState* pipeline) noexcept
{
    ID3D12Pageable* graphicsNative = nullptr;
    return pipeline_binding::GraphicsPipelineView::TryUnwrapPageable(pipeline, graphicsNative)
        ? static_cast<ID3D12PipelineState*>(graphicsNative)
        : ScarlettDevice::UnwrapComputePipelineProxy(pipeline);
}

struct InitialPipelineBinding {
    ComPtr<ID3D12PipelineState> native;
    std::shared_ptr<const pc_compat::scarlett_compute::ComputePipelineRegistry::Entry> compute;
    bool useTitleRegistry = false;
    bool nativeIsCompute = false;
};

HRESULT ResolveInitialPipelineState(
    ScarlettCommandList* self,
    D3D12_COMMAND_LIST_TYPE listType,
    ID3D12PipelineState* initialState,
    InitialPipelineBinding& binding) noexcept
{
    if (!initialState) {
        return S_OK;
    }
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        return E_INVALIDARG;
    }
    const bool isCompute = listType == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (isCompute && self->computeRegistry) {
        binding.compute = self->computeRegistry->Find(initialState);
        if (binding.compute) {
            return S_OK;
        }
    }
    if (!isCompute &&
        ((self->pipelineRegistry && self->pipelineRegistry->Find(initialState)) ||
         (self->computeRegistry && self->computeRegistry->Find(initialState)))) {
        binding.useTitleRegistry = true;
        return S_OK;
    }
    if (self->pipelineRegistry || self->computeRegistry) {
        // A translated dispatch or draw requires title binding metadata.
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    ID3D12Pageable* graphicsNative = nullptr;
    const bool isGraphicsProxy = pipeline_binding::GraphicsPipelineView::TryUnwrapPageable(
        initialState, graphicsNative);
    auto* const native = isGraphicsProxy ? static_cast<ID3D12PipelineState*>(graphicsNative)
        : ScarlettDevice::UnwrapComputePipelineProxy(initialState);
    if (!native || FAILED(native->QueryInterface(IID_PPV_ARGS(binding.native.GetAddressOf()))) ||
        !binding.native) {
        return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE;
    }
    binding.nativeIsCompute = isCompute || !isGraphicsProxy;
    return S_OK;
}

void ApplyResolvedInitialPipelineState(
    ScarlettCommandList* self,
    ID3D12PipelineState* initialState,
    InitialPipelineBinding& binding) noexcept
{
    if (binding.compute) {
        MarkListDirty(self, kDirtyCompute);
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = true;
        self->computeRecording.BindComputePipeline(std::move(binding.compute), initialState);
    } else if (binding.useTitleRegistry) {
        MarkListDirty(self, kDirtyGraphicsRec | kDirtyCompute);
        ScarlettCommandList::SetGraphicsPipelineX(self, initialState);
    } else if (binding.native && self->desktop) {
        MarkListDirty(self, kDirtyGraphicsRec | kDirtyCompute);
        self->desktop->SetPipelineState(binding.native.Get());
        self->desktopGfxCache.InvalidatePso();
        self->graphicsPipelineIdentity = nullptr;
        self->lastPipelineWasCompute = binding.nativeIsCompute;
    }
}

} // namespace

void ApplyInitialPipelineState(
    ScarlettCommandList* self,
    D3D12_COMMAND_LIST_TYPE listType,
    ID3D12PipelineState* initialState) noexcept
{
    InitialPipelineBinding binding{};
    const HRESULT hr = ResolveInitialPipelineState(self, listType, initialState, binding);
    if (FAILED(hr)) {
        self->RecordFailure("InitialPipelineState", 0xC8, _ReturnAddress(), hr,
                            TraceArgValue(initialState));
        return;
    }
    ApplyResolvedInitialPipelineState(self, initialState, binding);
}

namespace {

HRESULT ResetCommandListWithInitialState(
    ScarlettCommandList* self,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState,
    UINT resetFlags)
{
    if (!self || !allocator || (resetFlags & ~kScarlettResetFlagsKnownMask) != 0u) {
        return E_INVALIDARG;
    }
    if (!self->closed) {
        return E_FAIL;
    }
    // Resolve the initial state before resetting the allocator or native list,
    // so the caller can retry an unavailable PSO on the same closed recording.
    InitialPipelineBinding binding{};
    const HRESULT bindHr = ResolveInitialPipelineState(self, self->titleListType, initialState, binding);
    if (FAILED(bindHr)) {
        return bindHr;
    }
    const bool nativeOnlyStandard = UsesNativeOnlyStandardRecording(self);
    ID3D12PipelineState* const nativeInitialState =
        nativeOnlyStandard ? binding.native.Get() : nullptr;
    const HRESULT flushHr = FlushHeldSubmissionsForCommandList(self);
    if (FAILED(flushHr)) return flushHr;
    // The held lane must be drained before taking this lock: its worker needs
    // the same mutex to submit and publish the retirement point.
    std::lock_guard submitLock(self->translatedSubmitMutex);
    if (CommandListCoreSideState* const preDetachSide = FindSideState(self)) {
        preDetachSide->DetachAllocatorReclaimToken();
    }
    const bool recordingSubmitted = self->submittedRecordingGeneration == self->recordingGeneration;
    const UINT64 completed = self->translatedSubmitFence && self->translatedSubmitValue
        ? self->translatedSubmitFence->GetCompletedValue() : 0ull;
    bool recordingRetired = !recordingSubmitted ||
        (self->translatedSubmitValue != 0ull && completed != UINT64_MAX &&
         completed >= self->translatedSubmitValue);
    for (const auto& item : self->recordingPrefixes) {
        const auto* prefix = reinterpret_cast<const ScarlettCommandList*>(item.Get());
        if (prefix->translatedSubmitFence && prefix->translatedSubmitValue) {
            const UINT64 done = prefix->translatedSubmitFence->GetCompletedValue();
            recordingRetired &= done != UINT64_MAX && done >= prefix->translatedSubmitValue;
        }
    }
    CommandListCoreSideState* const side = FindSideState(self);
    const D3D12_COMMAND_LIST_TYPE listType = side
        ? GetCachedListTypeFromSide(self, *side)
        : (self->desktop ? self->desktop->GetType() : D3D12_COMMAND_LIST_TYPE_DIRECT);
    std::shared_ptr<pc_compat::ScarlettDeferredOpenToken> deferredToken =
        side ? side->TakeDeferredOpenToken() : nullptr;
    ID3D12CommandAllocator* const targetNativeAllocator =
        pc_compat::ScarlettCommandAllocator::PrepareForCommandListReset(
            allocator, listType, /*closeDeferredOpen=*/!deferredToken);
    HRESULT hr = S_OK;
    bool skippedNativeReset = false;
    if (deferredToken) {
        if (!nativeInitialState && deferredToken->ClaimIfMatchingAllocator(targetNativeAllocator)) {
            skippedNativeReset = true;
            g_openListOptTelemetry.resetSkips.fetch_add(1ull, std::memory_order_relaxed);
        } else if (deferredToken->CloseIfStillOpen()) {
            g_openListOptTelemetry.closedByMismatch.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (!skippedNativeReset) {
            pc_compat::ScarlettCommandAllocator::CloseDeferredOpenLists(allocator);
        }
    }
    if (!skippedNativeReset) {
        // D3D12 permits Reset while a native list is executing, but not another
        // Execute of that same object. An alternate list avoids that CPU wait.
        // Preserve cross-queue and publication dependencies separately.
        const bool nativeBusy = self->translatedSubmitFence && self->translatedSubmitValue != 0ull &&
            completed != UINT64_MAX && completed < self->translatedSubmitValue;
        auto& spare = self->nativeSpare;
        bool rotated = false;
        if (nativeBusy && !self->externalNativeUnwrapActive && self->cachedDesktopDevice &&
            !self->slotMemoryUsedInList &&
            (!self->indirectClampScratch || !self->indirectClampScratch->NeedsFinalizeToCommon()) &&
            self->scratchArenaBlocks.empty()) {
            const UINT64 spareCompleted = spare.fence ? spare.fence->GetCompletedValue() : 0ull;
            const bool spareReady = !spare.list ||
                (spare.fence && spare.value != 0ull && spareCompleted != UINT64_MAX &&
                 spareCompleted >= spare.value);
            // If the single-slot spare is still executing on the same queue and
            // dominated by translatedSubmitFence/Value, recycle it into the pool
            // so >2-deep pipelining rotates cleanly without stalling.
            const bool spareBusySameQueue =
                spare.list != nullptr && !spareReady &&
                spare.fence.Get() == self->translatedSubmitFence.Get() &&
                spare.value <= self->translatedSubmitValue;
            if (spareReady || spareBusySameQueue) {
                ComPtr<ID3D12GraphicsCommandList> next;
                bool reuse = false;
                bool nextEverUnwrapped = false;
                if (spareReady && spare.list) {
                    hr = spare.list->Reset(targetNativeAllocator, nativeInitialState);
                    if (SUCCEEDED(hr)) {
                        next = std::move(spare.list);
                        nextEverUnwrapped = std::exchange(spare.everUnwrapped, false);
                        reuse = true;
                    }
                } else {
                    if (self->activePassShared &&
                        GetNativeCommandListPool().TryAcquireIdle(
                            self->activePassShared.get(), self->cachedDesktopDevice.Get(),
                            self->nativeNodeMask, listType, targetNativeAllocator, nativeInitialState, next)) {
                        hr = S_OK;
                        reuse = true;
                    } else {
                        hr = self->cachedDesktopDevice->CreateCommandList(
                            self->nativeNodeMask, listType, targetNativeAllocator, nativeInitialState,
                            IID_PPV_ARGS(next.GetAddressOf()));
                        if (SUCCEEDED(hr) && next) {
                            const wchar_t* typeTag = listType == D3D12_COMMAND_LIST_TYPE_DIRECT ? L"Direct" :
                                listType == D3D12_COMMAND_LIST_TYPE_COMPUTE ? L"Compute" :
                                listType == D3D12_COMMAND_LIST_TYPE_COPY ? L"Copy" : L"Other";
                            wchar_t name[96]{};
                            std::swprintf(name, std::size(name), L"ScarlettList_%ls_%p", typeTag, static_cast<void*>(self));
                            static_cast<void>(next->SetName(name));
                        }
                    }
                }
                if (SUCCEEDED(hr) && next) {
                    // Keep GPU debugger label synchronized without making native PrivateData authoritative.
                    static_cast<void>(next->SetName(
                        (side && side->hasDebugName) ? side->debugName.c_str() : L""));
                    if (spareBusySameQueue) {
                        if (!spare.everUnwrapped && self->activePassShared) {
                            const D3D12_COMMAND_LIST_TYPE spareType = spare.list->GetType();
                            GetNativeCommandListPool().Recycle(
                                self->activePassShared.get(), self->cachedDesktopDevice.Get(),
                                self->nativeNodeMask, spareType,
                                std::move(spare.list), std::move(spare.fence),
                                std::exchange(spare.value, 0ull));
                        } else {
                            spare.list.Reset();
                            spare.fence.Reset();
                            spare.value = 0ull;
                        }
                        spare.everUnwrapped = false;
                    }
                    if (!self->desktopEverUnwrapped) {
                        spare.list = std::move(self->desktop);
                        spare.fence = std::move(self->translatedSubmitFence);
                        spare.value = std::exchange(self->translatedSubmitValue, 0ull);
                        spare.everUnwrapped = false;
                    } else {
                        self->translatedSubmitFence.Reset();
                        self->translatedSubmitValue = 0ull;
                    }
                    self->desktop = std::move(next);
                    self->ResetCachedDesktopInterfaces();
                    self->desktopEverUnwrapped = nextEverUnwrapped;
                    rotated = true;
                    auto& phase = GetPhaseProfileCounters();
                    (reuse ? phase.nativeRecordingReused : phase.nativeRecordingCreated)
                        .fetch_add(1ull, std::memory_order_relaxed);
                }
            }
        }
        if (!rotated) {
            if (nativeBusy) GetPhaseProfileCounters().nativeRecordingFallback.fetch_add(1ull, std::memory_order_relaxed);
            hr = self->desktop->Reset(targetNativeAllocator, nativeInitialState);
        }
    }
    if (FAILED(hr)) {
        return hr;
    }
    self->recordingPrefixes.clear();
    // The replay fence protects this recording's staging slices. The
    // completion callback retains them and a fresh recording allocates
    // its own slices. A failed publication deliberately never signals
    // its fence and must not block a new recording on a different queue.
    // Native submission fences and cross-queue VA/PFN ordering are separate.
    self->translatedReadbackFence.Reset();
    self->translatedReadbackValue=0;
    const uint32_t dirty = side ? side->dirtyFlags : 0u;
    if (side) {
        // Sampling and recycling are owned by the query lease and may happen
        // on the retirement worker if this recording is still in flight.
        side->activeQueryResolved = false;
        side->activeQuerySlot = UINT32_MAX;
        side->activeQueryPool = nullptr;
        side->activeQueryLease.Reset();
        ClearPendingBarriersDiscard(side);
        side->placedBufferReadbacks.clear();
        for (const auto& batch : side->hwrtCompactionReadbacks) hwrt::RetireCompactionReadback(batch);
        ClearVectorCapped(side->hwrtCompactionReadbacks, 64u);
        side->retainedQueryHeaps.clear();
        ClearVectorCapped(side->retainedClearLeases, 256u);
        ClearVectorCapped(side->recordedValueWaits, 64u);
        ClearVectorCapped(side->recordedValueWrites, 64u);
        side->openNativeQueries = 0;
        side->openNativeOcclusionQueries = 0;
        side->openNativePipelineStatisticsQueries = 0;
        side->depthTwinPipelineStatisticsConflict = false;
        side->predicationBuffer = nullptr;
        side->hasShadingRate = false;
        side->dirtyFlags = 0u;
        side->ClearPerResetCaches();
        side->ClearFirstFailure();
    }

    self->closed = false;
    self->externalNativeUnwrapActive = false;
    self->externalNativeUsedInRecording = false;
    self->recordingStatus = S_OK;
    self->SetQuadSampleMask(std::nullopt);
    self->bundleOmWriteMask = 0u;
    ++self->recordingGeneration;
    cmdlist_barrier_state::ResetStatefulResourceTracking(*self);
    if (self->externalPassNotifier) {
        static_cast<ScarlettCommandListExternalPassNotifier*>(
            self->externalPassNotifier.get())->DiscardActiveScopeOnReset();
    }
    self->recordedJoinedLayouts.clear();
    self->recordedUnregisteredCopies.clear();
    ClearVectorCapped(self->writableBufferOwnership, 256u);
    ++self->indirectClampBarrierEpoch;
    // Release previous recording's dynamic descriptor leases immediately on Reset()
    // so lists reused for copy/barrier/UI passes never carry stale leases forward
    // into Close() or ExecuteCommandLists() keep-alive retention.
    self->PrepareDynamicTableLeases();
    // Clear this thread's graphics root-VA stable cache at the Reset boundary
    // so its strong references cannot outlive the retired recording.
    ClearCurrentThreadGraphicsRootVaStableCache();
    self->recentOpTotal = 0u;
    if (self->lastPipelineWasCompute) {
        self->lastPipelineWasCompute = false;
    }
    if (self->allocator.Get() != allocator) {
        self->allocator = allocator;
    }
    if ((dirty & kDirtyTimestamps) != 0u) {
        self->timestamps.Reset(recordingRetired);
    }
    if ((dirty & kDirtyFrameWrites) != 0u ||
        !self->frameMarkerUploads.empty() ||
        !self->deferredCompletionWrites.empty()) {
        ClearVectorCapped(self->frameMarkerUploads, 8192u);
        ClearVectorCapped(self->deferredCompletionWrites, 8192u);
        self->frameWrites.ResetDestination();
    }
    if ((dirty & kDirtyScratchArena) != 0u && !self->scratchArenaBlocks.empty()) {
        if (!recordingRetired) self->scratchArenaBlocks.clear();
        else for (auto& blk : self->scratchArenaBlocks) blk.cursor = 0;
    }
    if ((dirty & kDirtyTransfers) != 0u ||
        !self->transferResources.empty() ||
        self->transferResourceIndexActive) {
        self->ResetTransferResources(32768u);
    } else {
        self->transferResourcesGeneration = self->recordingGeneration;
    }
    ClearVectorCapped(
        self->nativeComputeBoundLeasesScratch,
        pc_compat::scarlett_compute::ComputeCommandRecording::kMaxRootTables);
    if ((dirty & kDirtyIa) != 0u) {
        const bool vbStagingUsed =
            !self->vertexBufferStaging.uploads.empty() ||
            !self->vertexBufferStaging.regions.empty() ||
            !self->vertexBufferStaging.activeMappedChunks.empty() ||
            self->vertexBufferStaging.pendingVbValidMask != 0u ||
            self->vertexBufferStaging.pendingVbDirtyMask != 0u ||
            self->vertexBufferStaging.hasPendingIb ||
            self->vertexBufferStaging.pendingIbDirty ||
            self->vertexBufferStaging.pendingIbUnbindRequested;
        if (vbStagingUsed) {
            self->vertexBufferStaging.Reset(recordingRetired);
        } else if (!self->vertexBufferStaging.recycledChunks.empty()) {
            self->vertexBufferStaging.NoteUnusedReset(recordingRetired);
        }
        if (self->lastStagedVbVa != 0ull || vbStagingUsed) {
            self->lastStagedVbVa = 0;
            self->lastStagedVbBytes = 0;
            self->lastStagedVbStride = 0;
        }
        if (self->lastStagedIbVa != 0ull) {
            self->lastStagedIbVa = 0;
            self->lastStagedIbBytes = 0;
            self->lastNativeIbView = {};
        }
        self->ClearStagedIbFastCache();
    } else if (!self->vertexBufferStaging.recycledChunks.empty()) {
        self->vertexBufferStaging.NoteUnusedReset(recordingRetired);
    }
    if ((dirty & kDirtyDescHeaps) != 0u || !self->boundDescriptorHeaps.empty()) {
        ClearVectorCapped(self->boundDescriptorHeaps, 1024u);
    }
    if ((dirty & (kDirtyClearRes | kDirtyClearAttach | kDirtyDrawOrIndirect)) != 0u ||
        !self->clearResources.empty()) {
        ClearVectorCapped(self->clearResources, 4096u);
    }
    if ((dirty & kDirtyGraphicsRec) != 0u ||
        self->graphicsRecording.HasRetainedObjects() ||
        self->graphicsRecording.Active() != nullptr ||
        self->graphicsPipelineIdentity != nullptr ||
        self->lastBoundTitleRoot != nullptr) {
        self->graphicsRecording.Reset();
        self->graphicsPipelineIdentity = nullptr;
        self->lastBoundTitleRoot = nullptr;
    }
    if ((dirty & kDirtyCompute) != 0u ||
        self->computeRecording.HasRetainedObjects() ||
        self->computeRecording.ActiveTitlePso() != nullptr ||
        self->computeRecording.ActiveTitleRoot() != nullptr) {
        self->computeRecording.Reset();
    }
    if ((dirty & kDirtyGraphicsRootC32) != 0u) {
        self->stagedGraphicsRootConstants.Reset();
    }
    self->ResetTranslatedGraphicsArguments();
    self->slotMemoryUsedInList = false;
    self->hasUnleasedDirectViewTable = false;
    self->hasUnrestoredDefaultWrite = false;
    self->implicitTexReadStageMask = 0u;
    self->restoredAttachmentTargetHash = 0ull;
    self->gpuPassProfileLease.Reset();
    self->gbufferCaptureLease.Reset();
    self->gbufferDrawBeforeLeases.clear();
    self->gbufferCaptureFrame = {};
    self->gbufferCaptureRt0.Reset();
    self->gbufferCaptureRt1.Reset();
    self->gbufferCaptureDsv.Reset();
    self->gbufferCaptureRt0Format = DXGI_FORMAT_UNKNOWN;
    self->gbufferCaptureRt1Format = DXGI_FORMAT_UNKNOWN;
    self->gbufferCaptureDsvView = {};
    self->gbufferCaptureDraws = 0u;
    self->gbufferCaptureRtCount = 0u;
    self->slotMemoryReferences.Reset();
    self->slotMemoryRawWritePages.clear();
    self->activeDesktopGraphicsRoot = nullptr;
    self->desktopGraphicsRootClobbered = false;
    self->desktopGfxCache.InvalidateAll();
    cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
    if (self->lastStagedIbResource != nullptr) {
        self->ClearStagedIbFastCache();
    }
    if ((dirty & kDirtyDescHeaps) != 0u || self->activeDesktopDescriptorHeapCount != 0u) {
        self->activeDesktopDescriptorHeaps = {};
        self->activeDesktopDescriptorHeapCount = 0;
    }
    if ((dirty & kDirtyClearAttach) != 0u ||
        self->clearAttachments.count != 0u ||
        self->clearAttachments.depth.resource != nullptr) {
        ResetBoundAttachmentsInPlace(self->clearAttachments);
    }
    if (self->topology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED) {
        self->topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
    if (self->viewportStateSet) {
        self->viewportStateSet = false;
        self->lastViewportCount = 0u;
    }
    if (self->scissorStateSet) {
        self->scissorStateSet = false;
        self->lastScissorCount = 0u;
    }
    if (self->hasLastDepthBounds) {
        self->hasLastDepthBounds = false;
        self->lastDepthBoundsMin = 0.0f;
        self->lastDepthBoundsMax = 1.0f;
    }
    self->pixelShaderDepthForceZOrder = false;
    self->lastStencilRef = 0u;
    self->lastBlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
    if (!self->stream.Reset({})) {
        return E_UNEXPECTED;
    }
    // Close() only resolves CmdListGpuActiveLease on 3D lists. Skip heap-allocating
    // leases and recording GPU begin-timestamps during 2D/loading frames and unit tests.
    const bool activeQueryRelevant =
        self->activePassShared != nullptr &&
        (self->activePassShared->scene3dFramesPresented.load(std::memory_order_relaxed) > 0u ||
         self->activePassShared->translated3dDrawsThisFrame.load(std::memory_order_relaxed) > 0u ||
         self->activePassShared->translatedMeshDrawsThisFrame.load(std::memory_order_relaxed) > 0u);
    if (activeQueryRelevant) {
        if (CommandListCoreSideState* const activeSide = GetOrCreateSideState(self)) {
            if (!activeSide->hasListType) {
                activeSide->listType = self->desktop->GetType();
                activeSide->hasListType = true;
            }
            if (activeSide->listType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                activeSide->listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
                if (!activeSide->activeQueryInitialized) {
                    activeSide->cachedActiveQueryPool = GetOrCreateCmdListGpuActivePool(self);
                    activeSide->activeQueryInitialized = true;
                }
                const auto& pool = activeSide->cachedActiveQueryPool;
                if (pool && !pool->failed && pool->queryHeap) {
                    const UINT slot = pool->AllocateSlot();
                    if (slot != UINT32_MAX) {
                        auto* lease = new (std::nothrow) CmdListGpuActiveLease(pool, slot);
                        if (lease) {
                            activeSide->activeQueryLease.Attach(lease);
                            self->desktop->EndQuery(pool->queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u);
                            activeSide->activeQueryPool = pool.get();
                            activeSide->activeQuerySlot = slot;
                            activeSide->activeQueryResolved = false;
                        } else {
                            pool->FreeSlot(slot);
                        }
                    }
                }
                if (pc_compat::gpu_pass_profiler::IsEnabled()) {
                    ComPtr<ID3D12Device> devHold;
                    ID3D12Device* dev = self->cachedDesktopDevice.Get();
                    if (!dev && self->desktop && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(devHold.GetAddressOf())))) {
                        dev = devHold.Get();
                    }
                    self->gpuPassProfileLease = pc_compat::gpu_pass_profiler::AcquireRecordingLease(
                        dev, self->desktop.Get());
                }
            }
        }
    }
    if (!nativeOnlyStandard && initialState != nullptr) {
        ApplyResolvedInitialPipelineState(self, initialState, binding);
        if (FAILED(self->recordingStatus)) {
            return self->recordingStatus;
        }
    }
    if (ShouldEmitHotDebugTrace() && IsTraceListIdentityEnabledFast()) {
        self->TraceIdentity("reset");
    }
    return S_OK;
}

HRESULT STDMETHODCALLTYPE VTableReset(
    ScarlettCommandList* self,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState)
{
    return ResetCommandListWithInitialState(self, allocator, initialState, 0u);
}

void STDMETHODCALLTYPE VTableClearState(
    ScarlettCommandList* self,
    ID3D12PipelineState* pipelineState)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed || !self->desktop) {
        self->RecordFailure("ClearState", 0x58, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(pipelineState));
        return;
    }
    const D3D12_COMMAND_LIST_TYPE listType = self->titleListType;
    if (!pc_compat::scarlett_recording::detail::IsDirectOrCompute(listType)) {
        self->RecordFailure("ClearState", 0x58, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            TraceArgValue(pipelineState), static_cast<UINT>(listType));
        return;
    }
    InitialPipelineBinding binding{};
    const HRESULT bindHr = ResolveInitialPipelineState(self, listType, pipelineState, binding);
    if (FAILED(bindHr)) {
        self->RecordFailure("ClearState", 0x58, _ReturnAddress(), bindHr, TraceArgValue(pipelineState));
        return;
    }
    const bool nativeOnlyStandard = UsesNativeOnlyStandardRecording(self);
    ID3D12PipelineState* const nativePipeline =
        nativeOnlyStandard ? binding.native.Get() : nullptr;
    CommandListCoreSideState* const side = FindSideState(self);
    FlushPendingBarriersIfAny(self);
    self->RestoreTextureStates();
    self->desktop->ClearState(nativePipeline);
    // ClearState does not retire earlier native commands in this recording.
    self->graphicsRecording.ClearBindings();
    self->graphicsPipelineIdentity = nullptr;
    self->SetQuadSampleMask(std::nullopt);
    self->lastBoundTitleRoot = nullptr;
    self->computeRecording.ClearBindings();
    self->lastPipelineWasCompute = false;
    self->stagedGraphicsRootConstants.Reset();
    self->ResetTranslatedGraphicsArguments();
    self->activeDesktopGraphicsRoot = nullptr;
    self->desktopGraphicsRootClobbered = false;
    self->desktopGfxCache.InvalidateAll();
    cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
    if (self->lastStagedIbResource != nullptr) {
        self->ClearStagedIbFastCache();
    }
    self->activeDesktopDescriptorHeaps = {};
    self->activeDesktopDescriptorHeapCount = 0;
    ResetBoundAttachmentsInPlace(self->clearAttachments);
    self->topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    self->viewportStateSet = false;
    self->lastViewportCount = 0u;
    self->scissorStateSet = false;
    self->lastScissorCount = 0u;
    self->hasLastDepthBounds = false;
    self->lastDepthBoundsMin = 0.0f;
    self->lastDepthBoundsMax = 1.0f;
    self->pixelShaderDepthForceZOrder = false;
    self->lastStencilRef = 0u;
    self->lastBlendFactor = {1.0f, 1.0f, 1.0f, 1.0f};
    self->vertexBufferStaging.pendingVbValidMask = 0u;
    self->vertexBufferStaging.pendingVbDirtyMask = 0u;
    self->vertexBufferStaging.hasPendingIb = false;
    self->vertexBufferStaging.pendingIbDirty = false;
    self->vertexBufferStaging.pendingIbUnbindRequested = false;
    if (side) {
        side->predicationBuffer = nullptr;
        side->hasShadingRate = false;
    }
    if (!nativeOnlyStandard && pipelineState != nullptr) {
        ApplyResolvedInitialPipelineState(self, pipelineState, binding);
    }
}

HRESULT STDMETHODCALLTYPE VTableResetX(
    ScarlettCommandList* self,
    ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState,
    UINT flags)
{
    return ResetCommandListWithInitialState(self, allocator, initialState, flags);
}

} // namespace

bool ScarlettCommandList::RetainDirectlyIndexedHeap(ID3D12DescriptorHeap* heap, UINT64 textureUavEpoch) noexcept
{
    if (textureUavEpoch && (!heap || !descriptors)) {
        RecordFailure("DirectTextureUavHeap", 0u, nullptr, DXGI_ERROR_INVALID_CALL);
        return false;
    }
    if (!heap) return true;
    auto existing = std::find_if(boundDescriptorHeaps.begin(), boundDescriptorHeaps.end(),
        [heap](const BoundDescriptorHeap& bound) { return bound.native == heap; });
    if (existing != boundDescriptorHeaps.end() && existing->directlyIndexed) {
        // Later read-only uses cannot relax a previous store's barrier contract.
        if (textureUavEpoch && existing->textureUavEpoch && existing->textureUavEpoch != textureUavEpoch) {
            RecordFailure("DirectTextureUavEpoch", 0u, nullptr, DXGI_ERROR_INVALID_CALL,
                          existing->textureUavEpoch, textureUavEpoch);
            return false;
        }
        if (textureUavEpoch) existing->textureUavEpoch = textureUavEpoch;
        return true;
    }
    const auto titleOwner = descriptors && (existing == boundDescriptorHeaps.end() || existing->owner.Get() == heap)
        ? descriptors->AcquireTitleHeapOwner(heap) : nullptr;
    try {
        if (existing == boundDescriptorHeaps.end()) {
            existing = boundDescriptorHeaps.emplace(boundDescriptorHeaps.end(), heap, titleOwner.Get());
        } else if (titleOwner) {
            existing->owner = titleOwner;
        }
        existing->directlyIndexed = true;
        existing->textureUavEpoch = textureUavEpoch;
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::length_error&) {
        return false;
    }
}

void STDMETHODCALLTYPE ScarlettCommandList::SetDescriptorHeapsX(ScarlettCommandList* self, UINT count,
                                                                void* const* heaps)
{
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            count, TraceArgValue(heaps));
        return;
    }
    ID3D12DescriptorHeap* native[2]{};
    IUnknown* titleOwners[2]{};
    if (count > std::size(native) || (count && !heaps)) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_INVALIDARG, count, TraceArgValue(heaps));
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        if (!heaps[i] || *static_cast<const void* const*>(heaps[i]) != GetScarlettDescriptorHeapVTable()) {
            self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_NOINTERFACE, count, i, TraceArgValue(heaps[i]));
            return;
        }
        auto* title = static_cast<ScarlettDescriptorHeap*>(heaps[i]);
        native[i] = title->Visible();
        if (!native[i]) {
            // Validate the whole replacement set before changing any native bindings.
            self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_INVALIDARG,
                                count, i, TraceArgValue(title));
            return;
        }
        if (title->translated) {
            titleOwners[i] = reinterpret_cast<IUnknown*>(title);
        }
    }
    const HRESULT hr = pc_compat::scarlett_recording::BindDescriptorHeaps(self->desktop.Get(), {native, count});
    if (FAILED(hr)) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), hr, count);
        return;
    }
    // A guest heap bind can replace an internally installed fallback sampler.
    // Invalidate the native-state proof even when the guest heap set is unchanged.
    self->computeRecording.InvalidateDesktopPipeline();
    self->desktopGfxCache.InvalidateHeapsAndRoot();
    const auto previousHeaps = std::span(self->activeDesktopDescriptorHeaps.data(),
                                         self->activeDesktopDescriptorHeapCount);
    if (count != previousHeaps.size() ||
        !std::is_permutation(previousHeaps.begin(), previousHeaps.end(), native, native + count)) {
        self->translatedGraphicsTables = {};
    }
    self->activeDesktopDescriptorHeapCount = count;
    self->activeDesktopDescriptorHeaps = {};
    for (UINT i = 0; i < count; ++i) {
        self->activeDesktopDescriptorHeaps[i] = native[i];
    }
    MarkListDirtyFast(self, kDirtyDescHeaps);
    try {
        for (UINT i = 0; i < count; ++i) {
            auto* heap = native[i];
            const auto same = [heap](const auto& retained) { return retained.native == heap; };
            auto& retained = self->boundDescriptorHeaps;
            const auto existing = std::find_if(retained.begin(), retained.end(), same);
            if (existing == retained.end()) {
                retained.emplace_back(heap, titleOwners[i]);
            } else if (titleOwners[i] && existing->owner.Get() != titleOwners[i]) {
                // A translated bind may already have retained the native heap.
                // The title owner also keeps the bridge registration and CPU mirror.
                existing->owner = titleOwners[i];
            }
        }
    } catch (const std::bad_alloc&) {
        self->RecordFailure("SetDescriptorHeapsX", 0x100, _ReturnAddress(), E_OUTOFMEMORY, count);
    }
}

namespace cmdlist_core_detail {

// A wait must follow previously recorded work rather than gate that prefix.
// Close the runnable prefix and resume the logical recording on a fresh
// native list. Each segment has its own GPU and CPU publication boundary.
HRESULT SealValuePrefix(ScarlettCommandList* self, CommandListCoreSideState& side)
{
    const auto type = GetCachedListTypeFromSide(self, side);
    if ((type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COPY)) {
        return E_NOTIMPL;
    }
    // An open guest query is scoped to its native command list.
    if (side.openNativeQueries != 0) return DXGI_ERROR_INVALID_CALL;
    if (self->recordingPrefixes.size() >= 64) return E_OUTOFMEMORY;
    try {
        self->recordingPrefixes.reserve(self->recordingPrefixes.size() + 1);
        auto native = self->desktop;
        auto* prefix = new (std::nothrow) ScarlettCommandList(std::move(native),
            self->allocator.Get(), self->poolView, self->descriptors, self->guestDevice.Get());
        if (!prefix) return E_OUTOFMEMORY;
        prefix->standardView = self->standardView;
        // Initialize the ABI prefix before taking a COM reference.
        if (!prefix->stream.Initialize(self->stream.Prefix().vtable, 1)) {
            delete prefix;
            return E_OUTOFMEMORY;
        }
        ComPtr<IUnknown> owned;
        owned.Attach(reinterpret_cast<IUnknown*>(prefix));
        auto* prefixSide = GetOrCreateSideState(prefix);
        if (!prefixSide) return E_OUTOFMEMORY;
        side.sealingValuePrefix = true;
        const HRESULT closeHr = ScarlettCommandList::Close(self);
        side.sealingValuePrefix = false;
        if (FAILED(closeHr)) return closeHr;

        // Retain every native object used in this prefix independently of
        // subsequent changes to the parent's binding caches and leases.
        std::vector<IUnknown*> objects;
        auto append = [&](const auto& v) {
            for (const auto& obj : v) if (obj) objects.push_back(obj.Get());
        };
        for (const auto& block : self->scratchArenaBlocks)
            if (block.lifetime) objects.push_back(block.lifetime.Get());
        append(self->frameMarkerUploads);
        // Copy transferResources into prefix->segmentObjects while keeping
        // self->transferResources intact on self: the post-prefix segment can
        // still reference prior retained resources without re-retaining them
        // (e.g. side.predicationBuffer re-bound below and clearAttachments
        // restored via RestoreDesktopGraphicsAndHeapsAfterInternalBlit).
        append(self->transferResources);
        prefix->boundDescriptorHeaps = self->boundDescriptorHeaps;
        append(self->clearResources);
        if (self->attachmentScratch.rtvHeap) objects.push_back(self->attachmentScratch.rtvHeap.Get());
        if (self->attachmentScratch.dsvHeap) objects.push_back(self->attachmentScratch.dsvHeap.Get());
        self->vertexBufferStaging.AppendSubmissionObjects(objects);
        self->graphicsRecording.AppendSubmissionObjects(objects);
        std::sort(objects.begin(), objects.end(), std::less<>{});
        objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
        prefix->segmentObjects.reserve(objects.size());
        for (auto* obj : objects) prefix->segmentObjects.emplace_back(obj);

        ComPtr<ID3D12GraphicsCommandList> next;
        auto* allocator = pc_compat::ScarlettCommandAllocator::Unwrap(self->allocator.Get());
        bool reusedNative = false;
        bool nextEverUnwrapped = false;
        auto& spare = self->nativeSpare;
        if (spare.list && spare.list->GetType() == type) {
            const UINT64 spareCompleted = spare.fence ? spare.fence->GetCompletedValue() : 0ull;
            const bool spareReady = !spare.fence || spare.value == 0ull ||
                (spareCompleted != UINT64_MAX && spareCompleted >= spare.value);
            if (spareReady && SUCCEEDED(spare.list->Reset(allocator, nullptr))) {
                next = std::move(spare.list);
                spare.fence.Reset();
                spare.value = 0ull;
                nextEverUnwrapped = std::exchange(spare.everUnwrapped, false);
                reusedNative = true;
            }
        }
        if (!next && self->activePassShared && self->cachedDesktopDevice) {
            if (GetNativeCommandListPool().TryAcquireIdle(
                    self->activePassShared.get(), self->cachedDesktopDevice.Get(),
                    self->nativeNodeMask, type, allocator, nullptr, next)) {
                reusedNative = true;
            }
        }
        if (!next) {
            const HRESULT createHr = self->cachedDesktopDevice->CreateCommandList(
                self->nativeNodeMask, type, allocator, nullptr,
                IID_PPV_ARGS(next.GetAddressOf()));
            if (FAILED(createHr)) return createHr;
        }
        {
            auto& phase = GetPhaseProfileCounters();
            (reusedNative ? phase.nativeRecordingReused : phase.nativeRecordingCreated)
                .fetch_add(1ull, std::memory_order_relaxed);
        }
        static_cast<void>(next->SetName(side.hasDebugName ? side.debugName.c_str() : L""));

        prefix->recordingGeneration = self->recordingGeneration;
        const HRESULT umaHr = SealUmaListPrefix(self->cachedDesktopDevice.Get(),
            {self, self->bindingIdentity, self->recordingGeneration},
            {prefix, prefix->bindingIdentity, prefix->recordingGeneration});
        if (FAILED(umaHr)) return umaHr;

        prefix->recordingOwner = self;
        prefix->activePassShared = self->activePassShared;
        prefix->nativeNodeMask = self->nativeNodeMask;
        prefix->desktopEverUnwrapped = std::exchange(self->desktopEverUnwrapped, nextEverUnwrapped);
        prefix->externalNativeUsedInRecording = std::exchange(self->externalNativeUsedInRecording, false);
        self->externalNativeUnwrapActive = false;
        prefix->titleListType = self->titleListType;
        prefix->recordedJoinedLayouts = std::move(self->recordedJoinedLayouts);
        prefix->recordedUnregisteredCopies = std::move(self->recordedUnregisteredCopies);
        prefix->submittedRecordingGeneration = self->submittedRecordingGeneration;
        prefix->translatedSubmitFence = self->translatedSubmitFence;
        prefix->translatedSubmitValue = self->translatedSubmitValue;
        prefix->translatedReadbackFence = self->translatedReadbackFence;
        prefix->translatedReadbackValue = self->translatedReadbackValue;
        // Preserve only the incomplete cross-queue fence dependency on prefix;
        // keep self->nativeSpare.list warm on the parent so Reset() does not rebuild it.
        if (self->nativeSpare.fence && self->nativeSpare.value != 0ull) {
            const UINT64 spareCompleted = self->nativeSpare.fence->GetCompletedValue();
            if (spareCompleted == UINT64_MAX || spareCompleted < self->nativeSpare.value) {
                prefix->nativeSpare.fence = self->nativeSpare.fence;
                prefix->nativeSpare.value = self->nativeSpare.value;
            }
        }
        prefix->umaUploader = self->umaUploader;
        prefix->translatedPageDirectory = self->translatedPageDirectory;
        prefix->slotMemoryUsedInList = std::exchange(self->slotMemoryUsedInList, false);
        prefix->hasUnleasedDirectViewTable = std::exchange(self->hasUnleasedDirectViewTable, false);
        prefix->hasUnrestoredDefaultWrite = std::exchange(self->hasUnrestoredDefaultWrite, false);
        prefix->implicitTexReadStageMask = std::exchange(self->implicitTexReadStageMask, uint8_t{0u});
        prefix->restoredAttachmentTargetHash = std::exchange(self->restoredAttachmentTargetHash, 0ull);
        prefix->gpuPassProfileLease = std::move(self->gpuPassProfileLease);
        prefix->gbufferCaptureLease = std::move(self->gbufferCaptureLease);
        prefix->gbufferDrawBeforeLeases.swap(self->gbufferDrawBeforeLeases);
        self->gbufferCaptureFrame = {};
        self->gbufferCaptureRt0.Reset();
        self->gbufferCaptureRt1.Reset();
        self->gbufferCaptureDsv.Reset();
        self->gbufferCaptureRt0Format = DXGI_FORMAT_UNKNOWN;
        self->gbufferCaptureRt1Format = DXGI_FORMAT_UNKNOWN;
        self->gbufferCaptureDsvView = {};
        self->gbufferCaptureDraws = 0u;
        self->gbufferCaptureRtCount = 0u;
        prefix->slotMemoryReferences = std::move(self->slotMemoryReferences);
        prefix->slotMemoryRawWritePages.swap(self->slotMemoryRawWritePages);
        prefix->deferredCompletionWrites.swap(self->deferredCompletionWrites);
        prefix->writableBufferOwnership.swap(self->writableBufferOwnership);
        prefix->mappedTexReadbackWrites.swap(self->mappedTexReadbackWrites);
        prefix->timestamps = std::move(self->timestamps);
        self->timestamps = pc_compat::ScarlettTimestampReadback{};
        prefixSide->recordedValueWaits.swap(side.recordedValueWaits);
        prefixSide->recordedValueWrites.swap(side.recordedValueWrites);
        prefixSide->placedBufferReadbacks.swap(side.placedBufferReadbacks);
        prefixSide->hwrtCompactionReadbacks.swap(side.hwrtCompactionReadbacks);
        prefixSide->retainedQueryHeaps.swap(side.retainedQueryHeaps);
        prefixSide->retainedClearLeases.swap(side.retainedClearLeases);
        prefixSide->activeQueryLease = std::move(side.activeQueryLease);
        self->computeRecording.MoveSegmentReferencesTo(prefix->computeRecording);
        // Keep typed access to the immutable table slices so submission can
        // collect physical leases for their resources and UAV counters.
        self->TransferDynamicTableLeasesTo(*prefix);
        side.activeQueryResolved = false;
        side.activeQuerySlot = UINT32_MAX;
        side.activeQueryPool = nullptr;
        side.ClearPerResetCaches();
        self->recordingPrefixes.push_back(std::move(owned));
        self->desktop = std::move(next);
        // Preserve the active heap bindings, but the recorded accesses now
        // belong to the sealed prefix. The new segment records its own uses.
        for (auto& heap : self->boundDescriptorHeaps) {
            heap.directlyIndexed = false;
            heap.textureUavEpoch = 0;
        }
        self->ResetCachedDesktopInterfaces();
        self->desktopGfxCache.InvalidateAll();
        cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
        self->ClearStagedIbFastCache();
        prefix->closed = true;
        self->translatedSubmitFence.Reset();
        self->translatedSubmitValue = 0;
        self->translatedReadbackFence.Reset();
        self->translatedReadbackValue = 0;
        self->submittedRecordingGeneration = 0;
        self->closed = false;
        side.dirtyFlags &= ~kDirtyNativeSegmentWork;
        // Close already finalized this scratch in the old native list.
        // Its probe readbacks retire with that same sealed prefix.
        if (self->indirectClampScratch && self->indirectClampScratch->ProbeKind() !=
                pc_compat::ScarlettIndirectClampPass::ArgumentProbeKind::None) {
            prefix->indirectClampScratch = std::move(self->indirectClampScratch);
        } else {
            self->indirectClampScratch.reset();
        }
        ++self->indirectClampBarrierEpoch;
        ++self->cpuCopyMutationEpoch;
        self->computeRecording.BeginNativeSegment();
        self->graphicsRecording.BeginNativeSegment(self->desktop.Get(), !self->lastPipelineWasCompute);
        self->RestoreDesktopGraphicsAndHeapsAfterInternalBlit();
        if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            self->desktop->OMSetStencilRef(self->lastStencilRef);
            self->desktop->OMSetBlendFactor(self->lastBlendFactor.data());
            if (self->hasLastDepthBounds) {
                ComPtr<ID3D12GraphicsCommandList1> list1;
                if (FAILED(self->desktop.As(&list1))) return E_NOINTERFACE;
                list1->OMSetDepthBounds(self->lastDepthBoundsMin, self->lastDepthBoundsMax);
            }
            if (side.hasShadingRate) {
                ScarlettCommandList::SetShadingRateX(self, side.shadingRate, side.shadingRateCombiners.data());
            }
            auto& ia = self->vertexBufferStaging;
            ia.pendingVbDirtyMask |= ia.pendingVbValidMask;
            ia.pendingIbDirty |= ia.hasPendingIb;
        }
        if (type != D3D12_COMMAND_LIST_TYPE_COPY && side.predicationBuffer) {
            self->desktop->SetPredication(side.predicationBuffer, side.predicationOffset, side.predicationOp);
        }
        return self->recordingStatus;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

} // namespace cmdlist_core_detail

namespace {

// Standard WKPDID_D3DDebugObjectNameW GUID (matches desktop D3D12 SetName storage).
constexpr GUID kCmdListDebugObjectNameW = {
    0x429b8c22u, 0x9188u, 0x4b0cu,
    {0x87u, 0x42u, 0xacu, 0xb0u, 0xbfu, 0x85u, 0xc2u, 0x00u}};

HRESULT StoreCommandListPrivateBytesLocked(
    CommandListCoreSideState& side, REFGUID guid, UINT dataSize, const void* pData) noexcept
{
    auto it = std::find_if(side.privateData.begin(), side.privateData.end(),
        [&](const CommandListCoreSideState::PrivateDataEntry& e) { return IsEqualGUID(e.guid, guid); });
    if (dataSize == 0u || !pData) {
        if (it != side.privateData.end()) side.privateData.erase(it);
        return S_OK;
    }
    try {
        const auto* src = static_cast<const uint8_t*>(pData);
        if (it == side.privateData.end()) {
            CommandListCoreSideState::PrivateDataEntry entry{};
            entry.guid = guid;
            entry.bytes.assign(src, src + dataSize);
            side.privateData.push_back(std::move(entry));
        } else {
            // Finish the potentially allocating operation before changing the
            // authoritative value or releasing its existing COM reference.
            it->bytes.assign(src, src + dataSize);
            it->iface.Reset();
            it->isInterface = false;
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListGetPrivateData(
    ScarlettCommandList* self, REFGUID guid, UINT* pDataSize, void* pData)
{
    if (!self) return E_POINTER;
    if (!pDataSize) return E_INVALIDARG;
    std::lock_guard submitLock(self->translatedSubmitMutex);
    // Wrapper side-state is the single authoritative PrivateData store across native rotations.
    if (auto* side = FindSideState(self)) {
        for (const auto& entry : side->privateData) {
            if (!IsEqualGUID(entry.guid, guid)) continue;
            if (entry.isInterface) {
                constexpr UINT kPtrSize = static_cast<UINT>(sizeof(IUnknown*));
                if (!pData) {
                    *pDataSize = kPtrSize;
                    return S_OK;
                }
                if (*pDataSize < kPtrSize) {
                    *pDataSize = kPtrSize;
                    return DXGI_ERROR_MORE_DATA;
                }
                *pDataSize = kPtrSize;
                IUnknown* raw = entry.iface.Get();
                if (raw) raw->AddRef();
                std::memcpy(pData, &raw, kPtrSize);
                return S_OK;
            }
            const UINT reqSize = static_cast<UINT>(entry.bytes.size());
            if (!pData) {
                *pDataSize = reqSize;
                return S_OK;
            }
            if (*pDataSize < reqSize) {
                *pDataSize = reqSize;
                return DXGI_ERROR_MORE_DATA;
            }
            *pDataSize = reqSize;
            if (reqSize != 0u) std::memcpy(pData, entry.bytes.data(), reqSize);
            return S_OK;
        }
    }
    *pDataSize = 0u;
    return DXGI_ERROR_NOT_FOUND;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetPrivateData(
    ScarlettCommandList* self, REFGUID guid, UINT dataSize, const void* pData)
{
    if (!self) return E_POINTER;
    if (dataSize > 0u && !pData) return E_INVALIDARG;
    std::lock_guard submitLock(self->translatedSubmitMutex);
    auto* side = GetOrCreateSideState(self);
    if (!side) return E_OUTOFMEMORY;
    const HRESULT hr = StoreCommandListPrivateBytesLocked(*side, guid, dataSize, pData);
    if (SUCCEEDED(hr) && IsEqualGUID(guid, kCmdListDebugObjectNameW)) {
        if (dataSize == 0u || !pData) {
            side->debugName.clear();
            side->hasDebugName = false;
            if (self->desktop) static_cast<void>(self->desktop->SetName(L""));
        } else {
            const size_t wcharCount = dataSize / sizeof(wchar_t);
            const auto* wsrc = static_cast<const wchar_t*>(pData);
            size_t len = 0u;
            while (len < wcharCount && wsrc[len] != L'\0') ++len;
            try {
                side->debugName.assign(wsrc, len);
                side->hasDebugName = true;
                if (self->desktop) static_cast<void>(self->desktop->SetName(side->debugName.c_str()));
            } catch (const std::bad_alloc&) {
            }
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetPrivateDataInterface(
    ScarlettCommandList* self, REFGUID guid, const IUnknown* pData)
{
    if (!self) return E_POINTER;
    std::lock_guard submitLock(self->translatedSubmitMutex);
    auto* side = GetOrCreateSideState(self);
    if (!side) return E_OUTOFMEMORY;
    auto it = std::find_if(side->privateData.begin(), side->privateData.end(),
        [&](const CommandListCoreSideState::PrivateDataEntry& e) { return IsEqualGUID(e.guid, guid); });
    if (!pData) {
        if (it != side->privateData.end()) side->privateData.erase(it);
        return S_OK;
    }
    try {
        if (it == side->privateData.end()) {
            CommandListCoreSideState::PrivateDataEntry entry{};
            entry.guid = guid;
            entry.iface = const_cast<IUnknown*>(pData);
            entry.isInterface = true;
            side->privateData.push_back(std::move(entry));
        } else {
            it->bytes.clear();
            it->iface = const_cast<IUnknown*>(pData);
            it->isInterface = true;
        }
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListSetName(
    ScarlettCommandList* self, LPCWSTR name)
{
    if (!self) return E_POINTER;
    std::lock_guard submitLock(self->translatedSubmitMutex);
    if (!self->desktop) return E_POINTER;
    if (!name) return E_INVALIDARG;
    auto* side = GetOrCreateSideState(self);
    if (!side) return E_OUTOFMEMORY;
    std::wstring debugName;
    try {
        debugName.assign(name);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    const size_t byteLen = debugName.size() * sizeof(wchar_t);
    if (byteLen > (std::numeric_limits<UINT>::max)()) {
        return E_INVALIDARG;
    }
    // Stage every allocation before touching the native debug label. Once
    // SetName succeeds the wrapper commit consists only of noexcept moves.
    CommandListCoreSideState::PrivateDataEntry staged{};
    staged.guid = kCmdListDebugObjectNameW;
    auto findName = [&]() {
        return std::find_if(side->privateData.begin(), side->privateData.end(),
            [](const auto& entry) { return IsEqualGUID(entry.guid, kCmdListDebugObjectNameW); });
    };
    try {
        if (byteLen) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(debugName.data());
            staged.bytes.assign(bytes, bytes + byteLen);
            if (findName() == side->privateData.end()) {
                side->privateData.reserve(side->privateData.size() + 1u);
            }
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::length_error&) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = self->desktop->SetName(name);
    if (FAILED(hr)) return hr;
    auto it = findName();
    if (byteLen) {
        if (it == side->privateData.end()) {
            side->privateData.push_back(std::move(staged));
        } else {
            *it = std::move(staged);
        }
    } else if (it != side->privateData.end()) {
        side->privateData.erase(it);
    }
    side->debugName = std::move(debugName);
    side->hasDebugName = true;
    return hr;
}

D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE ScarlettCommandListGetType(
    ScarlettCommandList* self)
{
    if (!self || !self->desktop) {
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    }
    return self->titleListType;
}

HRESULT STDMETHODCALLTYPE ScarlettCommandListGetDevice(
    ScarlettCommandList* self, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!self || !self->desktop) {
        return E_POINTER;
    }
    if (self->guestDevice) {
        return self->guestDevice->QueryInterface(iid, out);
    }
    if (self->cachedDesktopDevice) {
        const HRESULT hr = self->cachedDesktopDevice->QueryInterface(iid, out);
        if (SUCCEEDED(hr)) {
            return hr;
        }
    }
    return self->desktop->GetDevice(iid, out);
}

void STDMETHODCALLTYPE VTableSetMarkerX(
    ScarlettCommandList*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE VTableBeginEventX(
    ScarlettCommandList*, UINT, const void*, UINT)
{
}

void STDMETHODCALLTYPE VTableEndEventX(ScarlettCommandList*)
{
}

template<UINT Slot>
void STDMETHODCALLTYPE VTablePipelineSyncX(
    ScarlettCommandList* self, UINT syncFlags, UINT controlFlags,
    D3D12_GPU_VIRTUAL_ADDRESS baseAddress, SIZE_T sizeBytes)
{
    if (!self || FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("PipelineSyncX", Slot, _ReturnAddress(), DXGI_ERROR_INVALID_CALL,
                            syncFlags, controlFlags, baseAddress);
        return;
    }
    const ScarlettResourceBarrierSyncParams params{syncFlags, controlFlags, baseAddress, sizeBytes};
    const HRESULT validation = ValidateScarlettSyncParams(&params, Slot == 0x418);
    if (FAILED(validation)) {
        self->RecordFailure("PipelineSyncX", Slot, _ReturnAddress(), validation,
                            syncFlags, controlFlags, baseAddress);
        return;
    }
    // Empty requests need no GPU barrier. Keep the existing conservative
    // global UAV barrier pending a resource/phase oracle for non-UAV accesses.
    if (syncFlags == 0u && controlFlags == 0u) {
        return;
    }
    static std::atomic<uint64_t> syncTrace{0};
    if (pc_compat::ShouldSampleHotTrace(syncTrace, false)) {
        pc_compat::Trace("[pc_compat] PipelineSyncX slot=0x%X flags=0x%X control=0x%X base=0x%llX size=%llu",
                         Slot, syncFlags, controlFlags, baseAddress, static_cast<UINT64>(sizeBytes));
    }
    FlushPendingBarriersIfAny(self);
    self->NotifyIndirectClampBarrierOrWrite(nullptr);
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListType(self);
    if (self->desktop &&
        (listType == D3D12_COMMAND_LIST_TYPE_DIRECT || listType == D3D12_COMMAND_LIST_TYPE_COMPUTE)) {
        pc_compat::srv_backing::CrossFormatAliasTwinRegistry::Instance().MarkAllActiveSourcesWritten();
        D3D12_RESOURCE_BARRIER uavBarrier{};
        uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uavBarrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        uavBarrier.UAV.pResource = nullptr;
        if (CommandListCoreSideState* const side = GetOrCreateSideState(self)) {
            EnqueueNativeBarrier(self, *side, uavBarrier);
            FlushPendingBarriersLocked(self, *side);
        } else {
            self->desktop->ResourceBarrier(1u, &uavBarrier);
        }
    }
    cmdlist_telemetry::IncBarriers();
}

// Thin vtable thunks for barrier flushing and dirty-flag tracking (keep full binary/header compatibility).
void STDMETHODCALLTYPE VTableDrawInstancedX(
    ScarlettCommandList* self, UINT vertexCount, UINT instanceCount,
    UINT startVertex, UINT startInstance)
{
    PrepareWorkAndMarkDirtyFast(self, kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers);
    return ScarlettCommandList::DrawInstancedX(
        self, vertexCount, instanceCount, startVertex, startInstance, _ReturnAddress());
}

void STDMETHODCALLTYPE VTableDrawIndexedInstancedX(
    ScarlettCommandList* self, UINT indexCount, UINT instanceCount,
    UINT startIndex, INT baseVertex, UINT startInstance)
{
    PrepareWorkAndMarkDirtyFast(self, kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers);
    return ScarlettCommandList::DrawIndexedInstancedX(
        self, indexCount, instanceCount, startIndex, baseVertex, startInstance, _ReturnAddress());
}

void STDMETHODCALLTYPE VTableDispatchX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ)
{
    PrepareWorkAndMarkDirtyFast(self, kDirtyCompute);
    if (self && self->desktop && !self->closed) {
        self->RestoreTextureStates();
    }
    ScarlettCommandList::DispatchCommon<0x70>(
        self, "DispatchX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, 0u, _ReturnAddress());
    if (self && self->desktopGfxCache.cmdList != nullptr) {
        self->desktopGfxCache.InvalidatePso();
        self->desktopGfxCache.InvalidateHeapsAndRoot();
    }
}

void STDMETHODCALLTYPE VTableDispatchWithFlagsX(
    ScarlettCommandList* self, UINT threadGroupCountX, UINT threadGroupCountY, UINT threadGroupCountZ, UINT flags)
{
    PrepareWorkAndMarkDirtyFast(self, kDirtyCompute);
    if (self && self->desktop && !self->closed) {
        self->RestoreTextureStates();
    }
    ScarlettCommandList::DispatchCommon<0x280>(
        self, "DispatchWithFlagsX", threadGroupCountX, threadGroupCountY, threadGroupCountZ, flags, _ReturnAddress());
    if (self && self->desktopGfxCache.cmdList != nullptr) {
        self->desktopGfxCache.InvalidatePso();
        self->desktopGfxCache.InvalidateHeapsAndRoot();
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsPipelineX(ScarlettCommandList* self, const void* titlePipeline)
{
    MarkListDirtyFast(self, kDirtyGraphicsRec);
    return ScarlettCommandList::SetGraphicsPipelineX(self, titlePipeline);
}

void STDMETHODCALLTYPE VTableSetGraphicsRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    MarkListDirtyFast(self, kDirtyGraphicsRec);
    const auto* previous = self->lastBoundTitleRoot;
    ScarlettCommandList::SetGraphicsRootSignatureX(self, titleRoot);
    if (previous != self->lastBoundTitleRoot) {
        self->ResetTranslatedGraphicsArguments();
    }
}

void STDMETHODCALLTYPE VTableSetGraphicsRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    MarkListDirtyFast(self, kDirtyGraphicsRootC32);
    ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
        self, rootParameterIndex, num32BitValues, pSrcData, destOffsetIn32BitValues);
    // Upstream staging guarantees destOffset < 64 on any successful non-empty write.
    if (SUCCEEDED(self->recordingStatus) && num32BitValues) {
        self->InvalidateTranslatedGraphicsArgument(rootParameterIndex);
    }
}

// One validation and staging path for all translated graphics root views.
// The translated binder consumes these title addresses/handles at draw time.
bool PrepareGraphicsRootView(ScarlettCommandList* self, UINT slot, UINT parameter,
                             UINT64 value, void* caller)
{
    if (!self || FAILED(self->recordingStatus)) return false;
    const HRESULT hr = self->closed ? DXGI_ERROR_INVALID_CALL
        : parameter >= ScarlettCommandList::kTranslatedGraphicsRootSlots ? E_INVALIDARG
        : pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(hr)) {
        self->RecordFailure("SetGraphicsRootViewX", slot, caller, hr, parameter, value);
        return false;
    }
    return true;
}

void STDMETHODCALLTYPE VTableSetGraphicsRootDescriptorTableX(
    ScarlettCommandList* self, UINT parameter, UINT64 titleHandle)
{
    if (!PrepareGraphicsRootView(self, 0x120, parameter, titleHandle, _ReturnAddress())) return;
    self->InvalidateTranslatedGraphicsArgument(parameter);
    self->translatedGraphicsTables[parameter] = {titleHandle != 0, titleHandle};
}

template<UINT Slot, D3D12_ROOT_PARAMETER_TYPE Type>
void STDMETHODCALLTYPE VTableSetGraphicsRootViewX(ScarlettCommandList* self, UINT parameter, UINT64 titleVA)
{
    if (!PrepareGraphicsRootView(self, Slot, parameter, titleVA, _ReturnAddress())) return;
    self->InvalidateTranslatedGraphicsArgument(parameter);
    self->translatedGraphicsRootDescriptors[parameter] = {titleVA != 0, Type, titleVA};
}

void STDMETHODCALLTYPE VTableSetGraphicsRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    MarkListDirtyFast(self, kDirtyGraphicsRootC32);
    const UINT32 val = static_cast<UINT32>(srcData);
    ScarlettCommandList::SetGraphicsRoot32BitConstantsX(
        self, rootParameterIndex, 1u, &val, destOffsetIn32BitValues);
    if (SUCCEEDED(self->recordingStatus)) {
        self->InvalidateTranslatedGraphicsArgument(rootParameterIndex);
    }
}

// GDKX 261000 D3D12XBOX_CMDLIST_DRIVER_HINT: sync-relaxation hints (2..4) allow
// the console driver to omit implicit clear/copy syncs; keeping standard D3D12
// synchronization is strictly stronger and semantically safe. Unknown features
// still invalidate this recording rather than silently succeeding.
UINT64 STDMETHODCALLTYPE VTableDriverHintX(ScarlettCommandList* self, UINT64 feature, UINT64 value)
{
    if (!self || FAILED(self->recordingStatus)) {
        return 0;
    }
    if (self->closed) {
        self->RecordFailure("DriverHintX", 0x328, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, feature, value);
        return 0;
    }
    constexpr UINT64 kDontSyncOnClear = 2u;
    constexpr UINT64 kDontSyncOnCopy = 3u;
    constexpr UINT64 kDontSyncOnClearOrCopy = 4u;
    if (feature == kDontSyncOnClear || feature == kDontSyncOnCopy || feature == kDontSyncOnClearOrCopy) {
        return 0;
    }
    self->RecordFailure("DriverHintX", 0x328, _ReturnAddress(), E_NOTIMPL, feature, value);
    return 0;
}

// Native DispatchMesh fallback for a standard working view. Every condition
// below must hold; otherwise this returns false without recording anything
// and the caller falls through to the existing translated path and its
// existing rejection, unchanged. The proved-native case is selected before
// TryDispatchTranslatedMesh because the translated demand for a plan-less
// binding records a first failure (slot 0x320 in
// TryRecordTranslatedGraphics) that would poison the recording before any
// later fallback could run.
bool TryDispatchNativeDesktopMesh(
    ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ) noexcept
{
    // Group bounds identical to the translated bridge
    // (translated_graphics_bridge.cpp TryRecordTranslatedDispatchMesh).
    constexpr UINT kMaxDimension = 65535u;
    constexpr UINT64 kMaxGroupsExclusive = UINT64{1} << 22;
    if (!groupsX || !groupsY || !groupsZ ||
        groupsX > kMaxDimension || groupsY > kMaxDimension || groupsZ > kMaxDimension ||
        UINT64{groupsX} * groupsY * groupsZ >= kMaxGroupsExclusive) {
        return false;
    }
    // Standard working view, still recording. Scarlett title views keep
    // title-address staging that only the translated path can resolve, so
    // they never qualify here. An externally unwrapped desktop list also
    // invalidates the wrapper-side state proof.
    if (!self || !self->standardView || self->closed || FAILED(self->recordingStatus) ||
        !self->desktop || self->desktop->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        self->externalNativeUnwrapActive || self->externalNativeUsedInRecording ||
        self->desktopEverUnwrapped ||
        self->lastPipelineWasCompute || self->computeRecording.ActivePso() ||
        self->quadSampleMask.has_value() ||
        FAILED(pipeline_binding::detail::ValidateVtableRecording(self->stream))) {
        return false;
    }
    // The active binding must be the registry binding for the recorded
    // graphics pipeline identity, created as a native desktop mesh PSO with
    // no translated plan, no published overlay and no pending compilation.
    const auto& binding = self->graphicsRecording.Active();
    if (!binding || !self->graphicsPipelineIdentity || !self->pipelineRegistry ||
        self->pipelineRegistry->Find(self->graphicsPipelineIdentity) != binding ||
        !binding->createdAsNativeDesktopMesh || binding->translatedPlan ||
        !binding->pipeline || !binding->root) {
        return false;
    }
    const auto& overlaySlot = binding->translatedOverlay.Slot();
    if (!overlaySlot || overlaySlot->HasOverlay() || overlaySlot->HasPendingCompilation()) {
        return false;
    }
    // Title-root and desktop-root identity must match the binding, and the
    // root binding must not have been clobbered since it was written to the
    // desktop list by the title/standard setter.
    if (!binding->titleRoot || binding->titleRoot != self->lastBoundTitleRoot ||
        !self->activeDesktopGraphicsRoot ||
        self->activeDesktopGraphicsRoot != binding->root.Get() ||
        self->desktopGraphicsRootClobbered) {
        return false;
    }
    // No unresolved title-address staging may remain: descriptor tables and
    // root views staged by the Scarlett setters are resolved only at draw
    // time by the translated path, and staged root constants are likewise
    // not proved to be present on the desktop list under this root.
    for (const auto& table : self->translatedGraphicsTables) {
        if (table.bound) return false;
    }
    for (const auto& rootDescriptor : self->translatedGraphicsRootDescriptors) {
        if (rootDescriptor.bound) return false;
    }
    for (UINT parameter = 0u; parameter < ScarlettCommandList::kTranslatedGraphicsRootSlots; ++parameter) {
        const UINT32* staged = nullptr;
        UINT stagedCount = 0u;
        if (self->stagedGraphicsRootConstants.TryGetPadded(parameter, staged, stagedCount)) {
            return false;
        }
    }
    // Device consistency reuses the existing binding validation, and the
    // desktop list must expose the native mesh dispatch entry point.
    if (FAILED(pipeline_binding::detail::ValidateGraphicsBinding(self->desktop.Get(), binding->pipeline.Get())) ||
        FAILED(pipeline_binding::detail::ValidateGraphicsBinding(self->desktop.Get(), binding->root.Get()))) {
        return false;
    }
    ID3D12GraphicsCommandList6* list6 = self->AcquireDesktopList6();
    if (!list6 || static_cast<ID3D12GraphicsCommandList*>(list6) != self->desktop.Get()) {
        return false;
    }
    PrepareWorkAndMarkDirty(self, kDirtyDrawOrIndirect | kDirtyTransfers);
    if (FAILED(self->recordingStatus)) {
        return false;
    }
    self->RestoreTextureStates();
    // Re-assert the proved pipeline and root on the desktop list through the
    // existing bind helpers (which re-validate device identity), so internal
    // segments recorded since the setter binds cannot leave stale desktop
    // state behind this dispatch.
    if (FAILED(pipeline_binding::BindGraphicsPipeline(self->desktop.Get(), binding->pipeline.Get())) ||
        FAILED(pipeline_binding::BindGraphicsRootSignature(self->desktop.Get(), binding->root.Get()))) {
        return false;
    }
    list6->DispatchMesh(groupsX, groupsY, groupsZ);
    return true;
}

void STDMETHODCALLTYPE VTableDispatchMesh(
    ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ)
{
    if (!self) {
        return;
    }
    if (TryDispatchNativeDesktopMesh(self, groupsX, groupsY, groupsZ)) {
        return;
    }
    if (ScarlettCommandList::TryDispatchTranslatedMesh(self, groupsX, groupsY, groupsZ, _ReturnAddress())) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DispatchMesh: recording rejected", 0x408, _ReturnAddress(),
                            self->closed ? DXGI_ERROR_INVALID_CALL : E_NOTIMPL,
                            groupsX, groupsY, groupsZ);
    }
}

void STDMETHODCALLTYPE VTableDispatchMeshX(
    ScarlettCommandList* self, UINT groupsX, UINT64 flags, UINT64 indirectArgs, UINT64 payload)
{
    if (!self) {
        return;
    }
    // The translated mesh PSO path only accepts pipelines without an
    // amplification stage. Its direct dispatch uses the explicit group count.
    if (indirectArgs == 0ull &&
        ScarlettCommandList::TryDispatchTranslatedMesh(self, groupsX, 1u, 1u, _ReturnAddress())) {
        return;
    }
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("DispatchMeshX: recording rejected", 0x320, _ReturnAddress(),
                            self->closed ? DXGI_ERROR_INVALID_CALL : E_NOTIMPL,
                            groupsX, flags, indirectArgs);
    }
    (void)payload;
}


void STDMETHODCALLTYPE VTableSetIndexBufferX(
    ScarlettCommandList* self, const D3D12_INDEX_BUFFER_VIEW* titleView)
{
    MarkListDirtyFast(self, kDirtyIa);
    return ScarlettCommandList::SetIndexBufferX(self, titleView);
}

void STDMETHODCALLTYPE VTableSetVertexBuffersX(
    ScarlettCommandList* self, UINT first, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views)
{
    MarkListDirtyFast(self, kDirtyIa);
    return ScarlettCommandList::SetVertexBuffersX(self, first, count, views);
}

void STDMETHODCALLTYPE VTableSetRenderTargetsX(
    ScarlettCommandList* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets,
    BOOL contiguous, const D3D12_CPU_DESCRIPTOR_HANDLE* depth)
{
    PrepareWorkAndMarkDirtyFast<false>(self, kDirtyClearAttach);
    if (self) {
        self->desktopGfxCache.InvalidateOmAndOverlay();
    }
    return ScarlettCommandList::SetRenderTargetsX(self, count, targets, contiguous, depth);
}

void STDMETHODCALLTYPE VTableSetComputeRootSignatureX(ScarlettCommandList* self, const void* titleRoot)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootSignatureX(self, titleRoot);
}

void STDMETHODCALLTYPE VTableSetComputeRootDescriptorTableX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 baseDescriptor)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootDescriptorTableX(self, rootParameterIndex, baseDescriptor);
}

void STDMETHODCALLTYPE VTableSetComputeRoot32BitConstantX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT srcData, UINT destOffsetIn32BitValues)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRoot32BitConstantX(
        self, rootParameterIndex, srcData, destOffsetIn32BitValues);
}

void STDMETHODCALLTYPE VTableSetComputeRoot32BitConstantsX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT num32BitValues,
    const void* pSrcData, UINT destOffsetIn32BitValues)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRoot32BitConstantsX(
        self, rootParameterIndex, num32BitValues, pSrcData, destOffsetIn32BitValues);
}

void STDMETHODCALLTYPE VTableSetComputeRootCbvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootCbvX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableSetComputeRootSrvX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootSrvX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableSetComputeRootUavX(
    ScarlettCommandList* self, UINT rootParameterIndex, UINT64 bufferLocation)
{
    MarkListDirtyFast(self, kDirtyCompute);
    return ScarlettCommandList::SetComputeRootUavX(self, rootParameterIndex, bufferLocation);
}

void STDMETHODCALLTYPE VTableExecuteIndirectX(
    ScarlettCommandList* self, void* cmdSig, UINT maxCount,
    void* argBuffer, UINT64 argOffset, void* countBuffer, UINT64 countOffset)
{
    if (!self) {
        return;
    }
    if (FAILED(self->recordingStatus)) {
        return;
    }
    if (self->closed) {
        self->RecordFailure("ExecuteIndirectX", 0x1E8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL, maxCount);
        return;
    }
    PrepareWorkAndMarkDirtyFast(self, kDirtyDrawOrIndirect | kDirtyTransfers);
    if (self->TryRecordTranslatedExecuteIndirect(
            cmdSig, maxCount, argBuffer, argOffset, countBuffer, countOffset, _ReturnAddress())) {
        if (self->desktopGfxCache.cmdList != nullptr) {
            self->desktopGfxCache.InvalidatePso();
            self->desktopGfxCache.InvalidateHeapsAndRoot();
        }
        return;
    }
    // The translated recorder normally publishes the precise failure itself.
    // Keep a fail-closed boundary if a future path forgets to do so.
    if (SUCCEEDED(self->recordingStatus)) {
        self->RecordFailure("ExecuteIndirectX: recording rejected", 0x1E8, _ReturnAddress(),
                            E_NOTIMPL, maxCount);
    }
}

bool PrepareStandardRecording(ScarlettCommandList* self, UINT slot, void* caller)
{
    if (FAILED(self->recordingStatus)) {
        return false;
    }
    const HRESULT hr = self->closed ? DXGI_ERROR_INVALID_CALL
        : pipeline_binding::detail::ValidateVtableRecording(self->stream);
    if (FAILED(hr)) {
        self->RecordFailure("Standard command list recording", slot, caller, hr);
        return false;
    }
    return true;
}

template<UINT Slot, auto Method, UINT WorkFlags = 0, class Signature = decltype(Method)>
struct StandardCommand;

template<UINT Slot, auto Method, UINT WorkFlags, class... Args>
struct StandardCommand<Slot, Method, WorkFlags, void (STDMETHODCALLTYPE ID3D12GraphicsCommandList::*)(Args...)> {
    static void STDMETHODCALLTYPE Record(ScarlettCommandList* self, Args... args)
    {
        if (!PrepareStandardRecording(self, Slot, _ReturnAddress())) {
            return;
        }
        if constexpr (WorkFlags != 0u) {
            PrepareWorkAndMarkDirty(self, WorkFlags);
            self->RestoreTextureStates();
        }
        (self->desktop.Get()->*Method)(UnwrapArgument(args)...);
    }

private:
    static ID3D12Resource* UnwrapArgument(ID3D12Resource* resource) noexcept
    {
        return pc_compat::ScarlettResource::Unwrap(resource);
    }

    template<class T>
    static T UnwrapArgument(T value) noexcept
    {
        return value;
    }
};

void STDMETHODCALLTYPE VTableStandardSetPipelineState(ScarlettCommandList* self, ID3D12PipelineState* pipeline)
{
    if (!PrepareStandardRecording(self, 0xC8, _ReturnAddress())) {
        return;
    }
    if (pipeline && self->pipelineRegistry) {
        // Registered passthrough PSOs need the same identity and fence
        // retention as an initial PSO. RecordPipeline also binds the
        // desktop PSO, so this path must not forward it a second time.
        const auto binding = self->pipelineRegistry->Find(pipeline);
        if (binding && binding->pipeline && !binding->translatedPlan) {
            VTableSetGraphicsPipelineX(self, pipeline);
            return;
        }
    }
    ID3D12PipelineState* const native = UnwrapCommandListPipelineState(pipeline);
    if (pipeline && !native) {
        self->RecordFailure("SetPipelineState", 0xC8, _ReturnAddress(), DXGI_ERROR_NOT_CURRENTLY_AVAILABLE);
        return;
    }
    // A subsequent raw or compute PSO invalidates mesh provenance.
    // ClearBindings preserves prior draws' retained objects until Reset.
    self->graphicsRecording.ClearBindings();
    self->graphicsPipelineIdentity = nullptr;
    self->desktop->SetPipelineState(native);
    self->SetQuadSampleMask(std::nullopt);
    self->desktopGfxCache.InvalidatePso();
}

void STDMETHODCALLTYPE VTableStandardSetGraphicsRootSignature(
    ScarlettCommandList* self, ID3D12RootSignature* root)
{
    if (!PrepareStandardRecording(self, 0x110, _ReturnAddress())) return;
    self->desktop->SetGraphicsRootSignature(root);
    // A standard root is already a desktop object. Preserve its exact
    // identity even when the caller sets it before the pipeline, and let
    // DispatchMesh verify both identities against the retained binding.
    MarkListDirtyFast(self, kDirtyGraphicsRec);
    if (self->lastBoundTitleRoot != root) {
        self->stagedGraphicsRootConstants.Reset();
        self->ResetTranslatedGraphicsArguments();
    }
    self->lastBoundTitleRoot = root;
    self->activeDesktopGraphicsRoot = root;
    self->desktopGraphicsRootClobbered = false;
}

template<bool Graphics>
void STDMETHODCALLTYPE VTableStandardSetRootTable(
    ScarlettCommandList* self, UINT rootIndex, D3D12_GPU_DESCRIPTOR_HANDLE handle)
{
    constexpr UINT slot = Graphics ? 0x120 : 0x118;
    if (!PrepareStandardRecording(self, slot, _ReturnAddress())) {
        return;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE native{};
    ID3D12DescriptorHeap* heap = nullptr;
    const HRESULT hr = self->descriptors ? self->descriptors->ResolveGpu(handle.ptr, 1, native, &heap) : E_FAIL;
    const auto active = std::span(self->activeDesktopDescriptorHeaps).first(self->activeDesktopDescriptorHeapCount);
    // A bundle can inherit the parent's heaps. Native ExecuteBundle validates
    // that the resolved heap matches the parent's binding.
    const bool inheritsHeaps = self->titleListType == D3D12_COMMAND_LIST_TYPE_BUNDLE && active.empty();
    if (FAILED(hr) || (!inheritsHeaps && std::find(active.begin(), active.end(), heap) == active.end())) {
        self->RecordFailure("SetRootDescriptorTable", slot, _ReturnAddress(), FAILED(hr) ? hr : E_INVALIDARG,
                            rootIndex, handle.ptr);
        return;
    }
    if constexpr (Graphics) {
        self->desktop->SetGraphicsRootDescriptorTable(rootIndex, native);
    } else {
        self->desktop->SetComputeRootDescriptorTable(rootIndex, native);
    }
}

constexpr UINT8 kBundleWroteStencilRef = 1u;
constexpr UINT8 kBundleWroteBlendFactor = 2u;

void STDMETHODCALLTYPE VTableStandardSetStencilRef(ScarlettCommandList* self, UINT ref)
{
    if (!PrepareStandardRecording(self, 0xC0u, _ReturnAddress())) return;
    self->desktop->OMSetStencilRef(ref);
    if (self->titleListType == D3D12_COMMAND_LIST_TYPE_BUNDLE && !self->desktopEverUnwrapped) {
        self->lastStencilRef = ref;
        self->bundleOmWriteMask |= kBundleWroteStencilRef;
    }
}

void STDMETHODCALLTYPE VTableStandardSetBlendFactor(ScarlettCommandList* self, const FLOAT* factors)
{
    if (!PrepareStandardRecording(self, 0xB8u, _ReturnAddress())) return;
    if (self->titleListType != D3D12_COMMAND_LIST_TYPE_BUNDLE || self->desktopEverUnwrapped) {
        self->desktop->OMSetBlendFactor(factors);
        return;
    }
    std::array<FLOAT, 4> values{1.0f, 1.0f, 1.0f, 1.0f};
    if (factors && !pc_compat::detail::SehCopyCurrentProcessMemory(values.data(), factors, sizeof(values))) {
        self->RecordFailure("OMSetBlendFactor", 0xB8u, _ReturnAddress(), E_INVALIDARG,
                            TraceArgValue(factors));
        return;
    }
    self->desktop->OMSetBlendFactor(factors ? values.data() : nullptr);
    self->lastBlendFactor = values;
    self->bundleOmWriteMask |= kBundleWroteBlendFactor;
}

void STDMETHODCALLTYPE VTableExecuteBundle(ScarlettCommandList* self, ID3D12GraphicsCommandList* bundle)
{
    if (!PrepareStandardRecording(self, 0xD8, _ReturnAddress())) {
        return;
    }
    if (!bundle || !self->desktop || self->titleListType != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        self->RecordFailure("ExecuteBundle", 0xD8, _ReturnAddress(), E_INVALIDARG);
        return;
    }
    const ScarlettCommandList* wrapper = nullptr;
    ComPtr<ID3D12GraphicsCommandList> nativeBundle;
    if (IsScarlettCommandListVTable(*reinterpret_cast<const void* const*>(bundle))) {
        wrapper = reinterpret_cast<const ScarlettCommandList*>(bundle);
        if (wrapper->titleListType != D3D12_COMMAND_LIST_TYPE_BUNDLE || !wrapper->closed ||
            FAILED(wrapper->recordingStatus) ||
            FAILED(pipeline_binding::detail::ValidateVtableRecording(wrapper->stream))) {
            self->RecordFailure("ExecuteBundle", 0xD8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL);
            return;
        }
        nativeBundle = wrapper->desktop;
    } else if (FAILED(bundle->QueryInterface(IID_PPV_ARGS(nativeBundle.GetAddressOf())))) {
        self->RecordFailure("ExecuteBundle", 0xD8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL);
        return;
    }
    // Native D3D12 exposes type and device identity, but no method to
    // inspect whether a raw bundle was closed. The desktop runtime checks that.
    ComPtr<IUnknown> parentDevice, bundleDevice;
    if (!nativeBundle || nativeBundle->GetType() != D3D12_COMMAND_LIST_TYPE_BUNDLE ||
        FAILED(self->desktop->GetDevice(IID_PPV_ARGS(parentDevice.GetAddressOf()))) ||
        FAILED(nativeBundle->GetDevice(IID_PPV_ARGS(bundleDevice.GetAddressOf()))) ||
        !parentDevice || parentDevice.Get() != bundleDevice.Get()) {
        self->RecordFailure("ExecuteBundle", 0xD8, _ReturnAddress(), DXGI_ERROR_INVALID_CALL);
        return;
    }
    if (wrapper) {
        for (const auto& heap : wrapper->boundDescriptorHeaps) {
            if (heap.directlyIndexed && !self->RetainDirectlyIndexedHeap(heap.native, heap.textureUavEpoch)) {
                self->RecordFailure("ExecuteBundle", 0xD8, _ReturnAddress(), E_OUTOFMEMORY);
                return;
            }
        }
    }
    PrepareWorkAndMarkDirtyFast(self, kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers);
    // A bundle inherits the parent output bindings and cannot set its own
    // render targets, so restoring bound attachments to their resting state
    // here would invalidate the very outputs the bundle draws into. Restore
    // tracked textures except the currently bound attachments.
    if (self->desktop && self->textureStates.HasTrackedResources()) {
        FlushPendingBarriersIfAny(self);
        std::array<CommandListTextureStates::AttachmentRange,
                   D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 2u> keep{};
        UINT keepCount = 0u;
        const auto addKeep = [&](const ScarlettClearView& view, UINT plane,
                                 D3D12_RESOURCE_STATES state) noexcept {
            if (!view.resource || keepCount >= keep.size()) {
                return;
            }
            CommandListTextureStates::AttachmentRange range{};
            if (SUCCEEDED(CommandListTextureStates::AttachmentRange::FromView(
                    view, view.resource->GetDesc(), plane, state, range))) {
                keep[keepCount++] = range;
            }
        };
        const UINT colorCount = (std::min)(self->clearAttachments.count,
                                           static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        for (UINT i = 0u; i < colorCount; ++i) {
            addKeep(self->clearAttachments.color[i], self->clearAttachments.color[i].planeSlice,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        if (self->clearAttachments.depth.resource) {
            // Keep both planes; the unused plane simply matches no
            // subresource for single-plane depth formats.
            addKeep(self->clearAttachments.depth, 0u, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            addKeep(self->clearAttachments.depth, 1u, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        }
        self->textureStates.Restore(*self->desktop.Get(),
            std::span<const CommandListTextureStates::AttachmentRange>(keep).first(keepCount));
    }
    self->desktop->ExecuteBundle(nativeBundle.Get());
    // Bundle OM writes carry out to the parent, including when an internal
    // pass or a native segment split later replays the parent's state.
    if (wrapper && !wrapper->desktopEverUnwrapped) {
        if (wrapper->bundleOmWriteMask & kBundleWroteStencilRef) self->lastStencilRef = wrapper->lastStencilRef;
        if (wrapper->bundleOmWriteMask & kBundleWroteBlendFactor) self->lastBlendFactor = wrapper->lastBlendFactor;
    }
    cmdlist_barrier_state::NotifyNativeFixedFunctionStateClobbered(*self);
    if (self->desktopGfxCache.cmdList != nullptr) {
        self->desktopGfxCache.InvalidatePso();
        self->desktopGfxCache.InvalidateHeapsAndRoot();
    }
}

// All unsupported GDKX recording entries preserve their verified x64
// argument and result classes. Void and non-HRESULT methods propagate
// failure through the recording status read by Close/submit.
template<UINT Slot, class Result, class... Args>
Result STDMETHODCALLTYPE RejectScarlettRecordingSlot(ScarlettCommandList* self, Args...)
{
    if (self) {
        self->RecordFailure("UnsupportedGdkxRecording", Slot, _ReturnAddress(), E_NOTIMPL);
    }
    if constexpr (std::is_same_v<Result, HRESULT>) {
        return E_NOTIMPL;
    } else if constexpr (!std::is_void_v<Result>) {
        return Result{};
    }
}

template<UINT Slot>
void STDMETHODCALLTYPE RejectDeprecatedRecordingSlot()
{
    // These two deprecated SDK entries have no self parameter.
    pc_compat::Trace("[pc_compat] Unsupported deprecated GDKX list slot=0x%X", Slot);
}

UINT64 STDMETHODCALLTYPE VTableLegacyResourceBarrierX(
    ScarlettCommandList* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
    if (self) ScarlettCommandList::ResourceBarrierX(self, count, barriers);
    // The translated legacy path records desktop synchronization itself.
    // No deferred Xbox cache-action flags remain for the caller to execute.
    // Recording errors are preserved in recordingStatus, not an action mask.
    return 0;
}

auto MakeScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool standardView = false)
{
    // GDKX 261000 ends at GraphicsCommandList8 (0x4A8).
    // Preserve all four wrapper views, but do not invent extension slots.
    std::array<FARPROC, 0x4A8 / sizeof(FARPROC) + 1> table{};
    table[0] = std::bit_cast<FARPROC>(&ScarlettCommandList::QueryInterface);
    table[1] = std::bit_cast<FARPROC>(&ScarlettCommandList::AddRef);
    table[2] = std::bit_cast<FARPROC>(&ScarlettCommandList::Release);
    table[0x18 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetPrivateData);
    table[0x20 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetPrivateData);
    table[0x28 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetPrivateDataInterface);
    table[0x30 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListSetName);
    table[0x38 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetDevice);
    table[0x40 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandListGetType);
    table[0x48 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::Close);
    table[0x50 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableReset);
    table[0x58 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableClearState);
    table[0xA0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetPrimitiveTopologyX);
    table[0x100 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetDescriptorHeapsX);
    table[0x78 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyBufferRegionX);
    table[0x80 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyTextureRegionX);
    table[0x88 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyResourceX);
    table[0x98 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ResolveSubresourceX);
    table[0xD0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableLegacyResourceBarrierX);
    table[0x2A8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyTextureRegionFlagsX);
    table[0x2B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyResourceFlagsX);
    if (computeBinding) {
        table[0x70 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchX);
        table[0x280 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchWithFlagsX);
        table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsPipelineX);
        table[0x108 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootSignatureX);
        table[0x118 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootDescriptorTableX);
        table[0x128 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRoot32BitConstantX);
        table[0x138 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRoot32BitConstantsX);
        table[0x148 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootCbvX);
        table[0x158 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootSrvX);
        table[0x168 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetComputeRootUavX);
    }
    if (graphicsBinding || computeBinding) {
        table[0x1E8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableExecuteIndirectX);
        table[0x4A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::AllocateCommandBufferMemoryX);
    }
    if (graphicsBinding) {
        table[0x60 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDrawInstancedX);
        table[0x68 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDrawIndexedInstancedX);
        table[0xA8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetViewportsX);
        table[0xB0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetScissorRectsX);
        table[0xB8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetBlendFactorX);
        table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetStencilRefX);
        table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsPipelineX);
        table[0xD8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableExecuteBundle);
        table[0x110 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootSignatureX);
        table[0x120 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootDescriptorTableX);
        table[0x130 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRoot32BitConstantX);
        table[0x140 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRoot32BitConstantsX);
        table[0x150 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootViewX<0x150, D3D12_ROOT_PARAMETER_TYPE_CBV>);
        table[0x160 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootViewX<0x160, D3D12_ROOT_PARAMETER_TYPE_SRV>);
        table[0x170 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetGraphicsRootViewX<0x170, D3D12_ROOT_PARAMETER_TYPE_UAV>);
        table[0x178 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetIndexBufferX);
        table[0x180 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetVertexBuffersX);
        table[0x190 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetRenderTargetsX);
        table[0x1F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::CopyMemoryToMemoryX);
        table[0x230 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetDepthBoundsX);
        table[0x258 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetGraphicsState258X);
        table[0x470 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetSampleCoverageMaskX);
    }
    table[0x198 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ClearDepthStencilX);
    table[0x1A0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::ClearRenderTargetX);
    table[0xE0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableBeginQueryX);
    table[0xE8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableEndQueryX);
    table[0xF0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResolveQueryDataX);
    table[0xF8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetPredicationX);
    table[0x1A8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableClearUnorderedAccessViewUintX);
    table[0x1B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableClearUnorderedAccessViewFloatX);
    table[0x1B8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDiscardResourceX);
    table[0x1C0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetMarkerX);
    table[0x1C8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableBeginEventX);
    table[0x1D0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableEndEventX);
    table[0x238 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteFrameMarkerX);
    table[0x240 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteTimestampX);
    table[0x248 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableWaitValue32X);
    table[0x250 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::WriteCompletionX);
    table[0x328 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(
        &VTableDriverHintX);
    table[0x3F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::SetShadingRateX);
    table[0x320 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchMeshX);
    table[0x408 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableDispatchMesh);
    table[0x418 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTablePipelineSyncX<0x418>);
    table[0x420 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTablePipelineSyncX<0x420>);
    table[0x458 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResetX);
    table[0x460 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableResourceBarrierX0x460);
    table[0x490 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettCommandList::BarrierX);
    if (standardView) {
        // Standard lists record native commands while retaining the Scarlett object ABI.
        using List = ID3D12GraphicsCommandList;
        const auto forward = [&]<UINT Slot, auto Method, UINT WorkFlags = 0>() {
            table[Slot / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&StandardCommand<Slot, Method, WorkFlags>::Record);
        };
        constexpr UINT draw = kDirtyIa | kDirtyDrawOrIndirect | kDirtyTransfers;
        forward.operator()<0x60, &List::DrawInstanced, draw>();
        forward.operator()<0x68, &List::DrawIndexedInstanced, draw>();
        forward.operator()<0x70, &List::Dispatch, kDirtyCompute>();
        forward.operator()<0x90, &List::CopyTiles, kDirtyTransfers>();
        forward.operator()<0xA0, &List::IASetPrimitiveTopology>();
        forward.operator()<0xA8, &List::RSSetViewports>();
        forward.operator()<0xB0, &List::RSSetScissorRects>();
        table[0xB8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetBlendFactor);
        table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetStencilRef);
        table[0xC8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetPipelineState);
        table[0xD8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableExecuteBundle);
        forward.operator()<0x108, &List::SetComputeRootSignature>();
        table[0x110 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetGraphicsRootSignature);
        table[0x118 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetRootTable<false>);
        table[0x120 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableStandardSetRootTable<true>);
        forward.operator()<0x128, &List::SetComputeRoot32BitConstant>();
        forward.operator()<0x130, &List::SetGraphicsRoot32BitConstant>();
        forward.operator()<0x138, &List::SetComputeRoot32BitConstants>();
        forward.operator()<0x140, &List::SetGraphicsRoot32BitConstants>();
        forward.operator()<0x148, &List::SetComputeRootConstantBufferView>();
        forward.operator()<0x150, &List::SetGraphicsRootConstantBufferView>();
        forward.operator()<0x158, &List::SetComputeRootShaderResourceView>();
        forward.operator()<0x160, &List::SetGraphicsRootShaderResourceView>();
        forward.operator()<0x168, &List::SetComputeRootUnorderedAccessView>();
        forward.operator()<0x170, &List::SetGraphicsRootUnorderedAccessView>();
        forward.operator()<0x178, &List::IASetIndexBuffer>();
        forward.operator()<0x180, &List::IASetVertexBuffers>();
        forward.operator()<0x188, &List::SOSetTargets>();
        table[0x190 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&VTableSetRenderTargetsX);
        forward.operator()<0x1E8, &List::ExecuteIndirect, draw>();
    }
    // Conditional slots receive a typed rejection only in views that do not
    // implement them. The same manifest is checked against real SDK types.
#define SCARLETT_LIST_FALLBACK(Slot, SdkTable, Name, ...) \
    if (!table[Slot / sizeof(FARPROC)]) table[Slot / sizeof(FARPROC)] = \
        std::bit_cast<FARPROC>(&RejectScarlettRecordingSlot<Slot, __VA_ARGS__>);
#define SCARLETT_LIST_DEPRECATED(Slot, SdkTable, Name) \
    if (!table[Slot / sizeof(FARPROC)]) table[Slot / sizeof(FARPROC)] = \
        std::bit_cast<FARPROC>(&RejectDeprecatedRecordingSlot<Slot>);
#include "../scarlett_list_fallback_slots.inl"
#undef SCARLETT_LIST_DEPRECATED
#undef SCARLETT_LIST_FALLBACK
    // A missing manifest entry is a programming error, not an ABI fallback.
    for (const auto entry : table) {
        if (!entry) std::terminate();
    }
    return table;
}

const auto kScarlettCommandListVTable = MakeScarlettCommandListVTable(false, false);
const auto kScarlettGraphicsBindingListVTable = MakeScarlettCommandListVTable(true, true);
const auto kScarlettComputeBindingListVTable = MakeScarlettCommandListVTable(false, true);
const auto kScarlettStandardListVTable = MakeScarlettCommandListVTable(false, false, true);

} // namespace

const FARPROC* GetScarlettCommandListVTable(bool graphicsBinding, bool computeBinding, bool standardView) noexcept
{
    return graphicsBinding
        ? kScarlettGraphicsBindingListVTable.data()
        : (computeBinding
            ? kScarlettComputeBindingListVTable.data()
               : (standardView
                      ? kScarlettStandardListVTable.data()
                      : kScarlettCommandListVTable.data()));
}

bool IsScarlettCommandListVTable(const void* vtable) noexcept
{
    return vtable == kScarlettCommandListVTable.data() ||
        vtable == kScarlettGraphicsBindingListVTable.data() ||
        vtable == kScarlettComputeBindingListVTable.data() ||
        vtable == kScarlettStandardListVTable.data();
}

bool ScarlettCommandList::TryDispatchTranslatedMesh(
    ScarlettCommandList* self, UINT groupsX, UINT groupsY, UINT groupsZ, void* caller) noexcept
{
    if (!self || !self->desktop || self->closed || FAILED(self->recordingStatus)) {
        return false;
    }
    PrepareWorkAndMarkDirty(self, kDirtyDrawOrIndirect | kDirtyTransfers);
    return self->TryRecordTranslatedGraphics(
        {TranslatedGraphicsOperation::DispatchMesh, groupsX, groupsY, groupsZ, 0, 0u, caller});
}

std::span<const ScarlettRecordedValueWait> RecordedCmdListValueWaits(const ScarlettCommandList* list) noexcept
{
    const auto* side = list ? FindSideState(list) : nullptr;
    return side ? std::span<const ScarlettRecordedValueWait>{side->recordedValueWaits}
                : std::span<const ScarlettRecordedValueWait>{};
}

std::span<const ScarlettRecordedValueWrite> RecordedCmdListValueWrites(const ScarlettCommandList* list) noexcept
{
    const auto* side = list ? FindSideState(list) : nullptr;
    return side ? std::span<const ScarlettRecordedValueWrite>{side->recordedValueWrites}
                : std::span<const ScarlettRecordedValueWrite>{};
}

} // namespace pc_compat::d3d12_internal
