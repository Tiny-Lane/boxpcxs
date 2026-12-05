#pragma once

#include "../binding/uav_shadow_copy.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../scarlett_gpu_written_tracker.h"

#include <d3d12.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

namespace pc_compat::d3d12_internal::translated_gfx_detail {

struct DirectBindlessShadowSyncEpochs {
    std::atomic<uint64_t> knownBufWriteEpoch{1ull};
    std::atomic<uint64_t> directBufUavWriteEpoch{1ull};
    std::atomic<uint64_t> heapMaterializedEpoch{1ull};
};

inline DirectBindlessShadowSyncEpochs& GetDirectBindlessShadowSyncEpochs() noexcept
{
    static DirectBindlessShadowSyncEpochs s_epochs{};
    return s_epochs;
}

inline void NoteDirectBindlessKnownBufWrite() noexcept
{
    GetDirectBindlessShadowSyncEpochs().knownBufWriteEpoch.fetch_add(1ull, std::memory_order_release);
}

inline void NoteDirectBindlessBufUavWrite() noexcept
{
    GetDirectBindlessShadowSyncEpochs().directBufUavWriteEpoch.fetch_add(1ull, std::memory_order_release);
}

inline void NoteDirectBindlessShadowHeapMaterialized() noexcept
{
    GetDirectBindlessShadowSyncEpochs().heapMaterializedEpoch.fetch_add(1ull, std::memory_order_release);
}

[[nodiscard]] inline uint64_t ComputeDirectBindlessShadowSourceEpoch(
    bool srcCanBeUavWritten,
    uint64_t srcWriteEpoch,
    uint64_t dirBufUavEpoch) noexcept
{
    if (!srcCanBeUavWritten) {
        return srcWriteEpoch;
    }
    return (srcWriteEpoch * 0x9E3779B97F4A7C15ull) ^
           (dirBufUavEpoch * 0xBF58476D1CE4E5B9ull) ^
           0xD6E8FEB86659FD93ull;
}

namespace direct_bindless_shadow_detail {

inline constexpr size_t kCleanSlots = 2048u;
inline constexpr size_t kCleanMask = kCleanSlots - 1u;
inline constexpr size_t kProbeLen = 8u;

struct CleanDirectShadowSlot {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    const ID3D12Resource* shadowRes = nullptr;
    const ID3D12Resource* srcRes = nullptr;
    UINT64 srcOffset = 0ull;
    UINT64 copyBytes = 0ull;
    uint64_t effectiveEpoch = 0ull;
};

struct ListFastStamp {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    const ID3D12DescriptorHeap* viewHeap = nullptr;
    uint64_t knownBufWriteEpoch = 0ull;
    uint64_t directBufUavWriteEpoch = 0ull;
    uint64_t rawTwinShadowEpoch = 0ull;
    uint64_t heapMaterializedEpoch = 0ull;
};

struct DirectBindlessShadowTls {
    ListFastStamp stamp{};
    std::array<CleanDirectShadowSlot, kCleanSlots> clean{};
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> entries{};
    std::vector<pc_compat::binding_common::PendingReadOnlyBufferShadowCopy> pendingCopies{};
    std::vector<D3D12_RESOURCE_BARRIER> preBarriers{};
    std::vector<D3D12_RESOURCE_BARRIER> postBarriers{};
};

inline DirectBindlessShadowTls& GetTls() noexcept
{
    thread_local DirectBindlessShadowTls s_tls{};
    return s_tls;
}

[[nodiscard]] inline size_t HashDirectShadowKey(
    const void* listKey,
    UINT64 recGen,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    UINT64 srcOffset,
    UINT64 copyBytes) noexcept
{
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shadowRes));
    h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcRes)) * 0x9E3779B97F4A7C15ull;
    h ^= srcOffset * 0xBF58476D1CE4E5B9ull;
    h ^= copyBytes * 0x94D049BB133111EBull;
    h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(listKey)) >> 4u;
    h ^= recGen;
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    return static_cast<size_t>(h) & kCleanMask;
}

[[nodiscard]] inline bool IsCleanDirectShadow(
    const DirectBindlessShadowTls& tls,
    const void* listKey,
    UINT64 recGen,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    UINT64 srcOffset,
    UINT64 copyBytes,
    uint64_t effectiveEpoch) noexcept
{
    const size_t base = HashDirectShadowKey(listKey, recGen, shadowRes, srcRes, srcOffset, copyBytes);
    for (size_t probe = 0u; probe < kProbeLen; ++probe) {
        const auto& slot = tls.clean[(base + probe) & kCleanMask];
        if (slot.listKey == listKey &&
            slot.recGen == recGen &&
            slot.shadowRes == shadowRes &&
            slot.srcRes == srcRes &&
            slot.srcOffset == srcOffset &&
            slot.copyBytes == copyBytes) {
            return slot.effectiveEpoch == effectiveEpoch;
        }
    }
    return false;
}

inline void RecordCleanDirectShadow(
    DirectBindlessShadowTls& tls,
    const void* listKey,
    UINT64 recGen,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    UINT64 srcOffset,
    UINT64 copyBytes,
    uint64_t effectiveEpoch) noexcept
{
    const size_t base = HashDirectShadowKey(listKey, recGen, shadowRes, srcRes, srcOffset, copyBytes);
    size_t reclaimIdx = base;
    bool foundReclaim = false;
    for (size_t probe = 0u; probe < kProbeLen; ++probe) {
        const size_t idx = (base + probe) & kCleanMask;
        auto& slot = tls.clean[idx];
        if (slot.listKey == listKey &&
            slot.recGen == recGen &&
            slot.shadowRes == shadowRes &&
            slot.srcRes == srcRes &&
            slot.srcOffset == srcOffset &&
            slot.copyBytes == copyBytes) {
            slot.effectiveEpoch = effectiveEpoch;
            return;
        }
        if (!foundReclaim && (slot.shadowRes == nullptr || slot.listKey != listKey || slot.recGen != recGen)) {
            reclaimIdx = idx;
            foundReclaim = true;
        }
    }
    tls.clean[reclaimIdx] = CleanDirectShadowSlot{
        listKey, recGen, shadowRes, srcRes, srcOffset, copyBytes, effectiveEpoch};
}

} // namespace direct_bindless_shadow_detail

// Synchronizes direct-bindless read-only buffer shadow copies (e.g. unaligned
// typed/structured/raw buffer SRVs and raw-twin mirrors on ResourceDescriptorHeap)
// before shaders with direct buffer-heap read access execute.
// - Fast path: O(1) epoch check per (list, recordingGeneration, viewHeap).
// - Slow path: deduplicates dirty read-only shadows, batches transitions into
//   one pre-copy barrier (with one global UAV barrier when any source may have
//   pending UAV writes) and one post-copy barrier, leaving shadows in COMMON for
//   implicit promotion on both direct and compute lists with zero post-draw restore.
template <class RefreshSourceFn, class UmaPoolStateFn, class RetainFn>
inline UINT SyncDirectBindlessReadOnlyBufferShadows(
    const void* listKey,
    UINT64 recGen,
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    RefreshSourceFn&& refreshSourceFn,
    UmaPoolStateFn&& umaPoolStateFn,
    RetainFn&& retainFn) noexcept
try
{
    if (!listKey || !desktop || !descriptors || !viewHeap) {
        return 0u;
    }

    const auto& epochs = GetDirectBindlessShadowSyncEpochs();
    const uint64_t knownEp = epochs.knownBufWriteEpoch.load(std::memory_order_acquire);
    const uint64_t dirUavEp = epochs.directBufUavWriteEpoch.load(std::memory_order_acquire);
    const uint64_t rawTwinEp = descriptors->RawTwinShadowEpoch();
    const uint64_t matEp = epochs.heapMaterializedEpoch.load(std::memory_order_acquire);

    auto& tls = direct_bindless_shadow_detail::GetTls();
    if (tls.stamp.listKey == listKey &&
        tls.stamp.recGen == recGen &&
        tls.stamp.viewHeap == viewHeap &&
        tls.stamp.knownBufWriteEpoch == knownEp &&
        tls.stamp.directBufUavWriteEpoch == dirUavEp &&
        tls.stamp.rawTwinShadowEpoch == rawTwinEp &&
        tls.stamp.heapMaterializedEpoch == matEp) {
        return 0u;
    }

    tls.entries.clear();
    const UINT count = descriptors->CollectDirectBindlessUavShadows(
        viewHeap, tls.entries, /*buffersOnly=*/true, /*rawTwinOnly=*/false);
    if (count == 0u) {
        tls.stamp = direct_bindless_shadow_detail::ListFastStamp{
            listKey, recGen, viewHeap, knownEp, dirUavEp, rawTwinEp, matEp};
        return 0u;
    }

    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    tls.pendingCopies.clear();
    bool needUavBarrier = false;
    bool allRetained = true;

    for (const auto& entry : tls.entries) {
        if (!entry.readOnly) {
            continue;
        }
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
        }

        const auto shadowDesc = shadowRes->GetDesc();
        if (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            continue;
        }
        const auto plan = binding_common::PlanBufferShadowCopy(entry, shadowDesc);
        if (plan.bytes == 0ull) {
            continue;
        }
        const auto srcDesc = srcRes->GetDesc();
        const bool srcCanBeUavWritten =
            !plan.uploadSource && ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
        const uint64_t srcWriteEp = gpuTracker.QueryWriteEpoch(srcRes);
        const uint64_t effEp = ComputeDirectBindlessShadowSourceEpoch(
            srcCanBeUavWritten, srcWriteEp, dirUavEp);

        if (direct_bindless_shadow_detail::IsCleanDirectShadow(
                tls, listKey, recGen, shadowRes, srcRes, entry.srcByteOffset, plan.bytes, effEp)) {
            continue;
        }
        bool shadowAlreadyQueued = false;
        for (const auto& queued : tls.pendingCopies) {
            if (queued.shadow == shadowRes) {
                shadowAlreadyQueued = true;
                break;
            }
        }
        if (shadowAlreadyQueued) {
            continue;
        }
        if (!retainFn(srcRes) || !retainFn(shadowRes)) {
            allRetained = false;
            continue;
        }

        // Skip CPU UMA refresh only for subranges explicitly tracked as GPU-written.
        // Shared ALLOW_UNORDERED_ACCESS arenas host both GPU-written dynamic outputs
        // and CPU-written static/vehicle geometry slices; RefreshBufferShadowSource
        // defers dirty CPU page uploads to the submit prologue and skips zero/clean
        // pages safely.
        if (!plan.uploadSource &&
            !gpuTracker.IsRangeWritten(srcRes, entry.srcByteOffset, plan.bytes)) {
            refreshSourceFn(entry, plan.bytes);
        }

        const D3D12_RESOURCE_STATES srcState = plan.uploadSource
            ? D3D12_RESOURCE_STATE_GENERIC_READ
            : umaPoolStateFn(srcRes);
        if (srcCanBeUavWritten) {
            needUavBarrier = true;
        }
        tls.pendingCopies.push_back(binding_common::PendingReadOnlyBufferShadowCopy{
            shadowRes, srcRes, entry.srcByteOffset, plan.bytes, srcState});
        direct_bindless_shadow_detail::RecordCleanDirectShadow(
            tls, listKey, recGen, shadowRes, srcRes, entry.srcByteOffset, plan.bytes, effEp);
    }

    if (!tls.pendingCopies.empty()) {
        binding_common::RecordBatchedReadOnlyBufferShadowCopies(
            desktop, tls.pendingCopies.data(), tls.pendingCopies.size(),
            needUavBarrier, tls.preBarriers, tls.postBarriers);
    }

    if (allRetained) {
        tls.stamp = direct_bindless_shadow_detail::ListFastStamp{
            listKey, recGen, viewHeap, knownEp, dirUavEp, rawTwinEp, matEp};
    }
    return static_cast<UINT>(tls.pendingCopies.size());
}
catch (...) {
    return 0u;
}

} // namespace pc_compat::d3d12_internal::translated_gfx_detail
