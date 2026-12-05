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
    static constexpr size_t kTrackedSourceWords = 8u;
    std::atomic<uint64_t> knownBufWriteEpoch{1ull};
    std::atomic<uint64_t> directBufUavWriteEpoch{1ull};
    std::atomic<uint64_t> heapMaterializedEpoch{1ull};
    std::array<std::atomic<uint64_t>, kTrackedSourceWords> trackedSourceMask{};
    std::atomic<uint32_t> hasAnyUavWritableShadow{0u};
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
inline constexpr size_t kListWriteSlots = 8u;
inline constexpr size_t kDirtyKnownSrcCap = 8u;
inline constexpr size_t kMetaCacheSlots = 512u;
inline constexpr size_t kMetaCacheMask = kMetaCacheSlots - 1u;

struct ShadowMetaCacheSlot {
    const ID3D12Resource* shadowRes = nullptr;
    const ID3D12Resource* srcRes = nullptr;
    uint64_t directMirrorEp = 0ull;
    UINT64 shadowWidth = 0ull;
    UINT64 srcWidth = 0ull;
    bool uploadSource = false;
    bool srcCanBeUavWritten = false;
    bool valid = false;
};

struct CleanDirectShadowSlot {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    const ID3D12Resource* shadowRes = nullptr;
    const ID3D12Resource* srcRes = nullptr;
    UINT64 srcOffset = 0ull;
    UINT64 copyBytes = 0ull;
    uint64_t effectiveEpoch = 0ull;
    bool umaRefreshed = false;
};

struct ListWriteState {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    uint64_t localKnownEp = 1ull;
    uint64_t localDirUavEp = 1ull;
    std::array<const ID3D12Resource*, kDirtyKnownSrcCap> dirtyKnownSrcs{};
    uint8_t dirtyKnownCount = 0u;
    bool dirtyKnownOverflow = false;
};

struct CachedReadOnlyShadow {
    ID3D12Resource* shadowRes = nullptr;
    ID3D12Resource* srcRes = nullptr;
    UINT64 srcOffset = 0ull;
    UINT64 copyBytes = 0ull;
    bool uploadSource = false;
    bool srcCanBeUavWritten = false;
};

struct CachedHeapSnapshot {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    const ID3D12DescriptorHeap* viewHeap = nullptr;
    uint64_t rawTwinShadowEpoch = 0ull;
    uint64_t heapMaterializedEpoch = 0ull;
    uint64_t directMirrorCacheEpoch = 0ull;
    uint64_t bindlessDirectBufferEpoch = 0ull;
    bool allRetained = true;
    std::vector<CachedReadOnlyShadow> shadows{};
    std::vector<size_t> uavWritableIndices{};
    std::vector<const ID3D12Resource*> uniqueSrcResources{};
};

struct ListFastStamp {
    const void* listKey = nullptr;
    UINT64 recGen = 0ull;
    const ID3D12DescriptorHeap* viewHeap = nullptr;
    uint64_t knownBufWriteEpoch = 0ull;
    uint64_t directBufUavWriteEpoch = 0ull;
    uint64_t localKnownEp = 0ull;
    uint64_t localDirUavEp = 0ull;
    uint64_t rawTwinShadowEpoch = 0ull;
    uint64_t heapMaterializedEpoch = 0ull;
    uint64_t directMirrorCacheEpoch = 0ull;
    uint64_t bindlessDirectBufferEpoch = 0ull;
};

struct DirectBindlessShadowTls {
    ListFastStamp stamp{};
    std::array<ListWriteState, kListWriteSlots> listWrites{};
    size_t nextListWriteVictim = 0u;
    std::array<ShadowMetaCacheSlot, kMetaCacheSlots> metaCache{};
    CachedHeapSnapshot snapshot{};
    std::array<CleanDirectShadowSlot, kCleanSlots> clean{};
    std::vector<pc_compat::ScarlettDescriptorBridge::UavShadowEntry> entries{};
    std::vector<pc_compat::binding_common::PendingReadOnlyBufferShadowCopy> pendingCopies{};
    std::vector<D3D12_RESOURCE_BARRIER> preBarriers{};
    std::vector<D3D12_RESOURCE_BARRIER> postBarriers{};
};

[[nodiscard]] inline size_t HashShadowMetaKey(
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes) noexcept
{
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shadowRes));
    h ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(srcRes)) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    return static_cast<size_t>(h) & kMetaCacheMask;
}

[[nodiscard]] inline const ShadowMetaCacheSlot* LookupShadowMetaCache(
    const DirectBindlessShadowTls& tls,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    uint64_t directMirrorEp) noexcept
{
    const auto& slot = tls.metaCache[HashShadowMetaKey(shadowRes, srcRes)];
    if (slot.valid &&
        slot.shadowRes == shadowRes &&
        slot.srcRes == srcRes &&
        slot.directMirrorEp == directMirrorEp) {
        return &slot;
    }
    return nullptr;
}

inline void StoreShadowMetaCache(
    DirectBindlessShadowTls& tls,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    uint64_t directMirrorEp,
    UINT64 shadowWidth,
    UINT64 srcWidth,
    bool uploadSource,
    bool srcCanBeUavWritten) noexcept
{
    tls.metaCache[HashShadowMetaKey(shadowRes, srcRes)] = ShadowMetaCacheSlot{
        shadowRes, srcRes, directMirrorEp, shadowWidth, srcWidth,
        uploadSource, srcCanBeUavWritten, true};
}

inline DirectBindlessShadowTls& GetTls() noexcept
{
    thread_local DirectBindlessShadowTls s_tls{};
    return s_tls;
}

inline ListWriteState& GetOrCreateListWriteState(
    DirectBindlessShadowTls& tls,
    const void* listKey,
    UINT64 recGen) noexcept
{
    size_t emptyIdx = kListWriteSlots;
    for (size_t i = 0u; i < kListWriteSlots; ++i) {
        auto& st = tls.listWrites[i];
        if (st.listKey == listKey && st.recGen == recGen) {
            return st;
        }
        if (emptyIdx == kListWriteSlots && st.listKey == nullptr) {
            emptyIdx = i;
        }
    }
    const size_t idx = (emptyIdx < kListWriteSlots)
        ? emptyIdx
        : (tls.nextListWriteVictim++ & (kListWriteSlots - 1u));
    tls.listWrites[idx] = ListWriteState{listKey, recGen, 1ull, 1ull, {}, 0u, false};
    return tls.listWrites[idx];
}

inline void RecordDirtyKnownSource(ListWriteState& st, const ID3D12Resource* srcRes) noexcept
{
    if (!srcRes || st.dirtyKnownOverflow) {
        return;
    }
    for (uint8_t i = 0u; i < st.dirtyKnownCount; ++i) {
        if (st.dirtyKnownSrcs[i] == srcRes) {
            return;
        }
    }
    if (st.dirtyKnownCount < kDirtyKnownSrcCap) {
        st.dirtyKnownSrcs[st.dirtyKnownCount++] = srcRes;
    } else {
        st.dirtyKnownOverflow = true;
    }
}

[[nodiscard]] inline bool IsDirtyKnownSource(
    const ListWriteState& st, const ID3D12Resource* srcRes) noexcept
{
    if (st.dirtyKnownOverflow) {
        return true;
    }
    for (uint8_t i = 0u; i < st.dirtyKnownCount; ++i) {
        if (st.dirtyKnownSrcs[i] == srcRes) {
            return true;
        }
    }
    return false;
}

inline void HashTrackedSourceBit(
    const ID3D12Resource* res, size_t& outWord, uint64_t& outBit) noexcept
{
    uint64_t h = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res));
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    constexpr size_t kTrackedSourceBitMask = DirectBindlessShadowSyncEpochs::kTrackedSourceWords * 64u - 1u;
    const size_t bitIdx = static_cast<size_t>(h) & kTrackedSourceBitMask;
    outWord = bitIdx >> 6u;
    outBit = uint64_t{1} << (bitIdx & 63u);
}

inline void MarkSourceTrackedGlobally(
    DirectBindlessShadowSyncEpochs& epochs, const ID3D12Resource* res) noexcept
{
    if (!res) {
        return;
    }
    size_t wordIdx = 0u;
    uint64_t bit = 0ull;
    HashTrackedSourceBit(res, wordIdx, bit);
    auto& word = epochs.trackedSourceMask[wordIdx];
    if ((word.load(std::memory_order_relaxed) & bit) == 0ull) {
        word.fetch_or(bit, std::memory_order_release);
    }
}

[[nodiscard]] inline bool MayTrackSourceGlobally(
    const DirectBindlessShadowSyncEpochs& epochs, const ID3D12Resource* res) noexcept
{
    if (!res) {
        return false;
    }
    size_t wordIdx = 0u;
    uint64_t bit = 0ull;
    HashTrackedSourceBit(res, wordIdx, bit);
    return (epochs.trackedSourceMask[wordIdx].load(std::memory_order_acquire) & bit) != 0ull;
}

[[nodiscard]] inline bool SnapshotTracksSource(
    const CachedHeapSnapshot& snap,
    const ID3D12Resource* res) noexcept
{
    if (!res) {
        return false;
    }
    if (snap.viewHeap == nullptr) {
        return true;
    }
    for (const ID3D12Resource* tracked : snap.uniqueSrcResources) {
        if (tracked == res) {
            return true;
        }
    }
    return false;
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

[[nodiscard]] inline bool QueryCleanDirectShadow(
    const DirectBindlessShadowTls& tls,
    const void* listKey,
    UINT64 recGen,
    const ID3D12Resource* shadowRes,
    const ID3D12Resource* srcRes,
    UINT64 srcOffset,
    UINT64 copyBytes,
    uint64_t effectiveEpoch,
    bool& outAlreadyUmaRefreshed) noexcept
{
    outAlreadyUmaRefreshed = false;
    const size_t base = HashDirectShadowKey(listKey, recGen, shadowRes, srcRes, srcOffset, copyBytes);
    for (size_t probe = 0u; probe < kProbeLen; ++probe) {
        const auto& slot = tls.clean[(base + probe) & kCleanMask];
        if (slot.listKey == listKey &&
            slot.recGen == recGen &&
            slot.shadowRes == shadowRes &&
            slot.srcRes == srcRes &&
            slot.srcOffset == srcOffset &&
            slot.copyBytes == copyBytes) {
            outAlreadyUmaRefreshed = slot.umaRefreshed;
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
    uint64_t effectiveEpoch,
    bool umaRefreshed) noexcept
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
            slot.umaRefreshed = slot.umaRefreshed || umaRefreshed;
            return;
        }
        if (!foundReclaim && (slot.shadowRes == nullptr || slot.listKey != listKey || slot.recGen != recGen)) {
            reclaimIdx = idx;
            foundReclaim = true;
        }
    }
    tls.clean[reclaimIdx] = CleanDirectShadowSlot{
        listKey, recGen, shadowRes, srcRes, srcOffset, copyBytes, effectiveEpoch, umaRefreshed};
}

[[nodiscard]] inline bool MergeCachedReadOnlyShadow(
    std::vector<CachedReadOnlyShadow>& shadows,
    const CachedReadOnlyShadow& candidate) noexcept
{
    for (auto& existing : shadows) {
        if (existing.shadowRes == candidate.shadowRes &&
            existing.srcRes == candidate.srcRes &&
            existing.srcOffset == candidate.srcOffset) {
            if (candidate.copyBytes > existing.copyBytes) {
                existing.copyBytes = candidate.copyBytes;
            }
            return true;
        }
    }
    return false;
}

template <class RetainFn>
inline void RebuildHeapShadowSnapshot(
    DirectBindlessShadowTls& tls,
    const void* listKey,
    UINT64 recGen,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    uint64_t rawTwinEp,
    uint64_t matEp,
    uint64_t directMirrorEp,
    uint64_t bindlessDirectBufEp,
    RetainFn&& retainFn)
{
    tls.snapshot.shadows.clear();
    tls.snapshot.uavWritableIndices.clear();
    tls.snapshot.uniqueSrcResources.clear();
    tls.snapshot.listKey = listKey;
    tls.snapshot.recGen = recGen;
    tls.snapshot.viewHeap = viewHeap;
    tls.snapshot.rawTwinShadowEpoch = rawTwinEp;
    tls.snapshot.heapMaterializedEpoch = matEp;
    tls.snapshot.directMirrorCacheEpoch = directMirrorEp;
    tls.snapshot.bindlessDirectBufferEpoch = bindlessDirectBufEp;
    tls.snapshot.allRetained = true;

    tls.entries.clear();
    const UINT count = descriptors->CollectDirectBindlessUavShadows(
        viewHeap, tls.entries, /*buffersOnly=*/true, /*rawTwinOnly=*/false);
    if (count == 0u) {
        return;
    }

    tls.snapshot.shadows.reserve(tls.entries.size());
    for (const auto& entry : tls.entries) {
        if (!entry.readOnly) {
            continue;
        }
        ID3D12Resource* const shadowRes = entry.shadowResource.Get();
        ID3D12Resource* const srcRes = entry.sourceNativeResource.Get();
        if (!shadowRes || !srcRes || shadowRes == srcRes) {
            continue;
        }
        binding_common::BufferShadowCopyPlan plan{};
        bool srcCanBeUavWritten = false;
        if (const auto* meta = LookupShadowMetaCache(tls, shadowRes, srcRes, directMirrorEp)) {
            plan = binding_common::PlanBufferShadowCopy(
                meta->srcWidth, meta->shadowWidth, entry.srcByteOffset, entry.copyByteSize,
                meta->uploadSource ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT,
                /*readOnly=*/true);
            srcCanBeUavWritten = meta->srcCanBeUavWritten;
        } else {
            const auto shadowDesc = shadowRes->GetDesc();
            if (shadowDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                continue;
            }
            const auto srcDesc = srcRes->GetDesc();
            if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
                continue;
            }
            D3D12_HEAP_PROPERTIES heap{};
            const auto heapType = SUCCEEDED(srcRes->GetHeapProperties(&heap, nullptr))
                ? heap.Type : D3D12_HEAP_TYPE_DEFAULT;
            plan = binding_common::PlanBufferShadowCopy(
                srcDesc.Width, shadowDesc.Width, entry.srcByteOffset, entry.copyByteSize,
                heapType, /*readOnly=*/true);
            srcCanBeUavWritten =
                !plan.uploadSource && ((srcDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0);
            if (heapType != D3D12_HEAP_TYPE_READBACK) {
                StoreShadowMetaCache(
                    tls, shadowRes, srcRes, directMirrorEp,
                    shadowDesc.Width, srcDesc.Width, plan.uploadSource, srcCanBeUavWritten);
            }
        }
        if (plan.bytes == 0ull) {
            continue;
        }
        const CachedReadOnlyShadow candidate{
            shadowRes, srcRes,
            entry.srcByteOffset, plan.bytes, plan.uploadSource, srcCanBeUavWritten};
        if (MergeCachedReadOnlyShadow(tls.snapshot.shadows, candidate)) {
            continue;
        }
        // Retain both source and shadow onto the recording command list now so the
        // non-owning raw pointers cached for (listKey, recGen) remain valid for
        // the lifetime of this command list with zero ComPtrs held in TLS.
        if (!retainFn(srcRes) || !retainFn(shadowRes)) {
            tls.snapshot.allRetained = false;
            continue;
        }
        const size_t idx = tls.snapshot.shadows.size();
        tls.snapshot.shadows.push_back(candidate);
        auto& epochs = GetDirectBindlessShadowSyncEpochs();
        if (srcCanBeUavWritten) {
            tls.snapshot.uavWritableIndices.push_back(idx);
            if (epochs.hasAnyUavWritableShadow.load(std::memory_order_relaxed) == 0u) {
                epochs.hasAnyUavWritableShadow.store(1u, std::memory_order_release);
            }
        }
        bool seenSrc = false;
        for (const ID3D12Resource* s : tls.snapshot.uniqueSrcResources) {
            if (s == srcRes) {
                seenSrc = true;
                break;
            }
        }
        if (!seenSrc) {
            tls.snapshot.uniqueSrcResources.push_back(srcRes);
            MarkSourceTrackedGlobally(epochs, srcRes);
        }
    }
    tls.entries.clear();
}

} // namespace direct_bindless_shadow_detail

// Notifies both the recording command list and (when any written resource is
// globally tracked as a direct-bindless buffer shadow source) concurrent or
// downstream command lists on other threads. Writes to resources with no
// direct-bindless read-only shadow perform only a lock-free bloom probe and
// zero atomic writes.
inline void NoteListDirectBindlessKnownBufWrites(
    const void* listKey,
    UINT64 recGen,
    ID3D12Resource* const* writtenResources,
    size_t count) noexcept
{
    if (!listKey || !writtenResources || count == 0u) {
        return;
    }
    auto& epochs = GetDirectBindlessShadowSyncEpochs();
    auto& tls = direct_bindless_shadow_detail::GetTls();
    const bool snapshotMatchesList =
        tls.snapshot.viewHeap != nullptr &&
        tls.snapshot.listKey == listKey &&
        tls.snapshot.recGen == recGen;
    bool hitsGlobalShadowSource = false;
    bool hitsLocalShadowSource = !snapshotMatchesList;
    for (size_t i = 0u; i < count; ++i) {
        const ID3D12Resource* const res = writtenResources[i];
        if (!res) {
            continue;
        }
        if (!hitsGlobalShadowSource &&
            direct_bindless_shadow_detail::MayTrackSourceGlobally(epochs, res)) {
            hitsGlobalShadowSource = true;
        }
        if (snapshotMatchesList && !hitsLocalShadowSource &&
            direct_bindless_shadow_detail::SnapshotTracksSource(tls.snapshot, res)) {
            hitsLocalShadowSource = true;
        }
    }
    if (hitsGlobalShadowSource) {
        epochs.knownBufWriteEpoch.fetch_add(1ull, std::memory_order_release);
    }
    if (!hitsLocalShadowSource && !hitsGlobalShadowSource) {
        return;
    }
    auto& st = direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listKey, recGen);
    ++st.localKnownEp;
    for (size_t i = 0u; i < count; ++i) {
        const ID3D12Resource* const res = writtenResources[i];
        if (res &&
            (!snapshotMatchesList ||
             direct_bindless_shadow_detail::SnapshotTracksSource(tls.snapshot, res) ||
             direct_bindless_shadow_detail::MayTrackSourceGlobally(epochs, res))) {
            direct_bindless_shadow_detail::RecordDirtyKnownSource(st, res);
        }
    }
}

// Notifies both the recording command list and (when any direct-bindless
// UAV-writable buffer shadow exists process-wide) other recording command
// lists so cross-list unknown-target buffer UAV writes never leave downstream
// UAV-writable shadow buffers stale.
inline void NoteListDirectBindlessBufUavWrite(
    const void* listKey,
    UINT64 recGen) noexcept
{
    if (!listKey) {
        return;
    }
    auto& tls = direct_bindless_shadow_detail::GetTls();
    auto& st = direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listKey, recGen);
    ++st.localDirUavEp;
    auto& epochs = GetDirectBindlessShadowSyncEpochs();
    if (epochs.hasAnyUavWritableShadow.load(std::memory_order_acquire) != 0u) {
        epochs.directBufUavWriteEpoch.fetch_add(1ull, std::memory_order_release);
    }
}

// Synchronizes direct-bindless read-only buffer shadow copies (e.g. unaligned
// typed/structured/raw buffer SRVs and raw-twin mirrors on ResourceDescriptorHeap)
// before shaders with direct buffer-heap read access execute.
// - Fast path: O(1) epoch check per (list, recordingGeneration, viewHeap).
// - Snapshot cache: caches non-owning heap read-only buffer shadow metadata in
//   TLS keyed on (listKey, recGen, viewHeap, rawTwinEp, matEp, directMirrorEp)
//   after retaining all resources on the recording command list, so per-list
//   write bumps require zero bridge/heap locks, zero COM calls, and zero TLS ComPtrs.
// - Slow path: refreshes CPU UMA prologue at most once per (list, recGen, shadow),
//   batches transitions into one pre-copy barrier (with one global UAV barrier
//   when any copied source is UAV-writable) and one post-copy barrier, leaving
//   shadows in COMMON for implicit promotion on direct and compute lists.
template <class RefreshSourceFn, class UmaPoolStateFn, class RetainFn>
inline UINT SyncDirectBindlessReadOnlyBufferShadows(
    const void* listKey,
    UINT64 recGen,
    ID3D12GraphicsCommandList* desktop,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* viewHeap,
    RefreshSourceFn&& refreshSourceFn,
    UmaPoolStateFn&& umaPoolStateFn,
    RetainFn&& retainFn,
    bool* outEmittedGlobalUavBarrier = nullptr) noexcept
try
{
    if (outEmittedGlobalUavBarrier) {
        *outEmittedGlobalUavBarrier = false;
    }
    if (!listKey || !desktop || !descriptors || !viewHeap) {
        return 0u;
    }

    const auto& epochs = GetDirectBindlessShadowSyncEpochs();
    const uint64_t knownEp = epochs.knownBufWriteEpoch.load(std::memory_order_acquire);
    const uint64_t dirUavEp = epochs.directBufUavWriteEpoch.load(std::memory_order_acquire);
    const uint64_t rawTwinEp = descriptors->RawTwinShadowEpoch();
    const uint64_t matEp = epochs.heapMaterializedEpoch.load(std::memory_order_acquire);
    const uint64_t directMirrorEp = descriptors->DirectMirrorCacheEpoch();
    const uint64_t bindlessDirectBufEp = descriptors->BindlessDirectBufferEpoch(viewHeap);

    auto& tls = direct_bindless_shadow_detail::GetTls();
    auto& listState = direct_bindless_shadow_detail::GetOrCreateListWriteState(tls, listKey, recGen);
    const uint64_t localKnownEp = listState.localKnownEp;
    const uint64_t localDirUavEp = listState.localDirUavEp;

    if (tls.stamp.listKey == listKey &&
        tls.stamp.recGen == recGen &&
        tls.stamp.viewHeap == viewHeap &&
        tls.stamp.knownBufWriteEpoch == knownEp &&
        tls.stamp.directBufUavWriteEpoch == dirUavEp &&
        tls.stamp.localKnownEp == localKnownEp &&
        tls.stamp.localDirUavEp == localDirUavEp &&
        tls.stamp.rawTwinShadowEpoch == rawTwinEp &&
        tls.stamp.heapMaterializedEpoch == matEp &&
        tls.stamp.directMirrorCacheEpoch == directMirrorEp &&
        tls.stamp.bindlessDirectBufferEpoch == bindlessDirectBufEp) {
        return 0u;
    }

    const bool snapshotCurrent =
        tls.snapshot.listKey == listKey &&
        tls.snapshot.recGen == recGen &&
        tls.snapshot.viewHeap == viewHeap &&
        tls.snapshot.rawTwinShadowEpoch == rawTwinEp &&
        tls.snapshot.heapMaterializedEpoch == matEp &&
        tls.snapshot.directMirrorCacheEpoch == directMirrorEp &&
        tls.snapshot.bindlessDirectBufferEpoch == bindlessDirectBufEp &&
        tls.snapshot.allRetained;
    if (!snapshotCurrent) {
        direct_bindless_shadow_detail::RebuildHeapShadowSnapshot(
            tls, listKey, recGen, descriptors, viewHeap,
            rawTwinEp, matEp, directMirrorEp, bindlessDirectBufEp, retainFn);
    }

    const auto& shadows = tls.snapshot.shadows;
    if (shadows.empty()) {
        if (tls.snapshot.allRetained) {
            tls.stamp = direct_bindless_shadow_detail::ListFastStamp{
                listKey, recGen, viewHeap, knownEp, dirUavEp,
                localKnownEp, localDirUavEp, rawTwinEp, matEp, directMirrorEp, bindlessDirectBufEp};
        }
        return 0u;
    }

    const bool onlyDirUavChanged =
        snapshotCurrent &&
        tls.stamp.listKey == listKey &&
        tls.stamp.recGen == recGen &&
        tls.stamp.viewHeap == viewHeap &&
        tls.stamp.knownBufWriteEpoch == knownEp &&
        tls.stamp.localKnownEp == localKnownEp &&
        tls.stamp.rawTwinShadowEpoch == rawTwinEp &&
        tls.stamp.heapMaterializedEpoch == matEp &&
        tls.stamp.directMirrorCacheEpoch == directMirrorEp &&
        tls.stamp.bindlessDirectBufferEpoch == bindlessDirectBufEp;

    if (onlyDirUavChanged && tls.snapshot.uavWritableIndices.empty()) {
        tls.stamp.directBufUavWriteEpoch = dirUavEp;
        tls.stamp.localDirUavEp = localDirUavEp;
        return 0u;
    }

    auto& gpuTracker = pc_compat::GpuWrittenResourceTracker::Instance();
    const uint64_t combinedDirUavEp =
        (dirUavEp * 0x9E3779B97F4A7C15ull) ^ (localDirUavEp * 0xBF58476D1CE4E5B9ull);

    tls.pendingCopies.clear();
    bool needUavBarrier = false;

    const auto processShadow = [&](const direct_bindless_shadow_detail::CachedReadOnlyShadow& sh) {
        ID3D12Resource* const shadowRes = sh.shadowRes;
        ID3D12Resource* const srcRes = sh.srcRes;
        const uint64_t srcWriteEp = gpuTracker.QueryWriteEpoch(srcRes);
        const uint64_t effEp = ComputeDirectBindlessShadowSourceEpoch(
            sh.srcCanBeUavWritten, srcWriteEp, combinedDirUavEp);

        bool alreadyUmaRefreshed = false;
        if (direct_bindless_shadow_detail::QueryCleanDirectShadow(
                tls, listKey, recGen, shadowRes, srcRes, sh.srcOffset, sh.copyBytes,
                effEp, alreadyUmaRefreshed)) {
            return;
        }

        // Schedule CPU UMA prologue refresh at most once per (list, recGen, shadow)
        // for subranges not explicitly tracked as GPU-written. The submit prologue
        // executes once before the command list begins; re-scheduling on later
        // same-list GPU UAV re-syncs only duplicates prologue work.
        bool refreshedNow = alreadyUmaRefreshed;
        if (!alreadyUmaRefreshed && !sh.uploadSource &&
            !gpuTracker.IsRangeWritten(srcRes, sh.srcOffset, sh.copyBytes)) {
            pc_compat::ScarlettDescriptorBridge::UavShadowEntry refreshEntry{};
            refreshEntry.shadowResource = shadowRes;
            refreshEntry.sourceNativeResource = srcRes;
            refreshEntry.srcByteOffset = sh.srcOffset;
            refreshEntry.copyByteSize = sh.copyBytes;
            refreshEntry.readOnly = true;
            refreshSourceFn(refreshEntry, sh.copyBytes);
            refreshedNow = true;
        }

        const D3D12_RESOURCE_STATES srcState = sh.uploadSource
            ? D3D12_RESOURCE_STATE_GENERIC_READ
            : umaPoolStateFn(srcRes);
        if (sh.srcCanBeUavWritten) {
            needUavBarrier = true;
        }
        tls.pendingCopies.push_back(binding_common::PendingReadOnlyBufferShadowCopy{
            shadowRes, srcRes, sh.srcOffset, sh.copyBytes, srcState});
        direct_bindless_shadow_detail::RecordCleanDirectShadow(
            tls, listKey, recGen, shadowRes, srcRes, sh.srcOffset, sh.copyBytes,
            effEp, refreshedNow);
    };

    const bool onlyLocalKnownChanged =
        snapshotCurrent &&
        tls.stamp.listKey == listKey &&
        tls.stamp.recGen == recGen &&
        tls.stamp.viewHeap == viewHeap &&
        tls.stamp.knownBufWriteEpoch == knownEp &&
        tls.stamp.directBufUavWriteEpoch == dirUavEp &&
        tls.stamp.localDirUavEp == localDirUavEp &&
        tls.stamp.rawTwinShadowEpoch == rawTwinEp &&
        tls.stamp.heapMaterializedEpoch == matEp &&
        tls.stamp.directMirrorCacheEpoch == directMirrorEp &&
        tls.stamp.bindlessDirectBufferEpoch == bindlessDirectBufEp &&
        !listState.dirtyKnownOverflow;

    if (onlyDirUavChanged) {
        for (const size_t idx : tls.snapshot.uavWritableIndices) {
            processShadow(shadows[idx]);
        }
    } else if (onlyLocalKnownChanged) {
        for (const auto& sh : shadows) {
            if (direct_bindless_shadow_detail::IsDirtyKnownSource(listState, sh.srcRes)) {
                processShadow(sh);
            }
        }
    } else {
        for (const auto& sh : shadows) {
            processShadow(sh);
        }
    }
    listState.dirtyKnownCount = 0u;
    listState.dirtyKnownOverflow = false;

    if (!tls.pendingCopies.empty()) {
        binding_common::RecordBatchedReadOnlyBufferShadowCopies(
            desktop, tls.pendingCopies.data(), tls.pendingCopies.size(),
            needUavBarrier, tls.preBarriers, tls.postBarriers);
        if (needUavBarrier && outEmittedGlobalUavBarrier) {
            *outEmittedGlobalUavBarrier = true;
        }
    }

    if (tls.snapshot.allRetained) {
        tls.stamp = direct_bindless_shadow_detail::ListFastStamp{
            listKey, recGen, viewHeap, knownEp, dirUavEp,
            localKnownEp, localDirUavEp, rawTwinEp, matEp, directMirrorEp, bindlessDirectBufEp};
    }
    return static_cast<UINT>(tls.pendingCopies.size());
}
catch (...) {
    return 0u;
}

} // namespace pc_compat::d3d12_internal::translated_gfx_detail
