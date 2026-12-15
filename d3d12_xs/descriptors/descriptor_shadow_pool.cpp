// Out-of-line unaligned raw buffer shadow pool, UAV/clear-view, copy/clear, and Heap helpers.
#include "../scarlett_descriptor_bridge.h"
#include "descriptor_neutral_upload.h"
#include "descriptor_null_texture.h"
#include "descriptor_xmem_sec_epoch.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_resource_pool_core.h"
#include "../memory/scarlett_write_watch_journal.h"

#include <functional>

namespace pc_compat {
namespace {

// Allocates a permanently CPU-mapped shader-read table buffer (stride table t255/t252
// or view-address table t251), preferring ReBAR GPU_UPLOAD with fallback to UPLOAD.
bool CreateMappedShaderTableBuffer(
    ID3D12Device* device, UINT64 widthBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& outBuf, void*& outMapped) noexcept
{
    outBuf.Reset();
    outMapped = nullptr;
    if (!device || widthBytes == 0ull) return false;
    static const bool s_allowGpuUpload = []() noexcept -> bool {
        char buf[16]{};
        const DWORD len = ::GetEnvironmentVariableA("PC_COMPAT_GPU_UPLOAD_HEAP", buf, static_cast<DWORD>(sizeof(buf)));
        return len == 0u || buf[0] != '0';
    }();
    bool tryGpuUpload = false;
    if (s_allowGpuUpload) {
        D3D12_FEATURE_DATA_ARCHITECTURE1 arch1{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
        tryGpuUpload =
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch1, sizeof(arch1))) &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16))) &&
            !arch1.UMA && (opt16.GPUUploadHeapSupported != FALSE);
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = widthBytes;
    desc.Height = 1u;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE noRead{0u, 0u};
    auto tryCreate = [&](D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initState) noexcept -> bool {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = heapType;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        Microsoft::WRL::ComPtr<ID3D12Resource> candidate;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initState, nullptr,
                                                   IID_PPV_ARGS(candidate.GetAddressOf())))) return false;
        void* mapped = nullptr;
        if (FAILED(candidate->Map(0u, &noRead, &mapped)) || !mapped) return false;
        outBuf = std::move(candidate);
        outMapped = mapped;
        return true;
    };
    return (tryGpuUpload && tryCreate(D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON)) ||
        tryCreate(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
}

} // namespace

ScarlettDescriptorBridge::OverflowDescriptorCache*
ScarlettDescriptorBridge::EnsureOverflowDescriptorCache() const noexcept
{
    if (auto* existing = overflowDescriptorCachePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    if (!device_) return nullptr;
    std::lock_guard<std::mutex> lock(overflowDescriptorCacheMutex_);
    if (auto* existing = overflowDescriptorCachePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    std::unique_ptr<OverflowDescriptorCache> created(new (std::nothrow) OverflowDescriptorCache());
    if (!created) return nullptr;
    const UINT inc = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc == 0u) return nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC mainDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, OverflowDescriptorCache::kSlotCount,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC scratchDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, OverflowDescriptorCache::kScratchCount,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(device_->CreateDescriptorHeap(&mainDesc, IID_PPV_ARGS(created->stagingHeap.GetAddressOf()))) ||
        !created->stagingHeap ||
        FAILED(device_->CreateDescriptorHeap(&scratchDesc, IID_PPV_ARGS(created->scratchHeap.GetAddressOf()))) ||
        !created->scratchHeap) {
        return nullptr;
    }
    created->stagingStart = created->stagingHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    created->scratchStart = created->scratchHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (created->stagingStart == 0ull || created->scratchStart == 0ull) return nullptr;
    created->descIncrement = inc;
    created->preTags.reset(
        new (std::nothrow) std::atomic<uint64_t>[OverflowDescriptorCache::kSlotCount]{});
    created->setVictimToggle.reset(
        new (std::nothrow) uint8_t[OverflowDescriptorCache::kSetCount]{});
    created->entries.reset(
        new (std::nothrow) OverflowDescriptorCache::Entry[OverflowDescriptorCache::kSlotCount]{});
    if (!created->preTags || !created->setVictimToggle || !created->entries) {
        return nullptr;
    }
    OverflowDescriptorCache* const raw = created.get();
    overflowDescriptorCache_ = std::move(created);
    overflowDescriptorCachePtr_.store(raw, std::memory_order_release);
    return raw;
}

template <typename PredFn>
bool ScarlettDescriptorBridge::SweepOverflowCacheEntries(
    OverflowDescriptorCache* ov,
    PredFn&& predicate,
    const uint64_t* stripeMask2,
    bool bumpSweepSeq,
    bool pendingRawOnly) noexcept
{
    if (!ov) return false;
    struct SweepGuard {
        OverflowDescriptorCache* cache = nullptr;
        ~SweepGuard() noexcept {
            if (cache) cache->activeSweeps.fetch_sub(1u, std::memory_order_release);
        }
    } sweepGuard{};
    if (bumpSweepSeq) {
        ov->activeSweeps.fetch_add(1u, std::memory_order_seq_cst);
        ov->sweepSeq.fetch_add(1ull, std::memory_order_seq_cst);
        sweepGuard.cache = ov;
    }
    using Cache = OverflowDescriptorCache;
    constexpr uint32_t kSlotsPerStripe = Cache::kSetsPerStripe * Cache::kWays;
    constexpr size_t kBatchCap = 64u;
    bool purgedAny = false;
    std::array<ComPtr<ID3D12Resource>, kBatchCap> retired{};
    const auto sweepStripe = [&](uint32_t s) noexcept {
        auto& stripe = ov->stripes[s];
        if (stripe.activeCount.load(std::memory_order_acquire) == 0u) return;
        if (pendingRawOnly && stripe.pendingRawCount.load(std::memory_order_acquire) == 0u) return;
        uint32_t slot = s * kSlotsPerStripe;
        const uint32_t endSlot = slot + kSlotsPerStripe;
        bool removedAnyInStripe = false;
        while (slot < endSlot) {
            size_t retiredCount = 0u;
            {
                std::unique_lock<descriptor_bridge_detail::SrwLock> writeLock(stripe.lock);
                for (; slot < endSlot; ++slot) {
                    auto& e = ov->entries[slot];
                    if ((e.flags & Cache::kFlagValid) == 0u) continue;
                    if (!predicate(e)) continue;
                    if (retiredCount + 7u > kBatchCap) break;
                    const bool wasPendingRaw = (e.flags & Cache::kFlagIsPendingRaw) != 0u;
                    ov->preTags[slot].store(0ull, std::memory_order_release);
                    auto stash = [&](ComPtr<ID3D12Resource>& r) noexcept {
                        if (r) retired[retiredCount++] = std::move(r);
                    };
                    stash(e.retainedRes);
                    stash(e.retainedCounter);
                    stash(e.extraRawShadowRes);
                    stash(e.shadowEntry.shadowResource);
                    stash(e.shadowEntry.sourceNativeResource);
                    stash(e.rawTwinShadowEntry.shadowResource);
                    stash(e.rawTwinShadowEntry.sourceNativeResource);
                    e = Cache::Entry{};
                    const uint32_t prev = stripe.activeCount.load(std::memory_order_relaxed);
                    if (prev > 0u) stripe.activeCount.store(prev - 1u, std::memory_order_release);
                    if (wasPendingRaw) {
                        const uint32_t prevPr = stripe.pendingRawCount.load(std::memory_order_relaxed);
                        if (prevPr > 0u) stripe.pendingRawCount.store(prevPr - 1u, std::memory_order_release);
                    }
                    removedAnyInStripe = true;
                    purgedAny = true;
                }
                if (slot >= endSlot && removedAnyInStripe) {
                    ov->RebuildStripeBloomLocked(s);
                }
            }
            for (size_t i = 0u; i < retiredCount; ++i) {
                retired[i].Reset();
            }
        }
    };
    if (stripeMask2 != nullptr) {
        for (uint32_t w = 0u; w < 2u; ++w) {
            uint64_t bits = stripeMask2[w];
            while (bits != 0ull) {
                const uint32_t bit = static_cast<uint32_t>(std::countr_zero(bits));
                bits &= bits - 1ull;
                const uint32_t s = (w << 6u) + bit;
                if (s < Cache::kStripeCount) sweepStripe(s);
            }
        }
    } else {
        for (uint32_t s = 0u; s < Cache::kStripeCount; ++s) {
            sweepStripe(s);
        }
    }
    return purgedAny;
}

bool ScarlettDescriptorBridge::PurgeOverflowResource(
    ID3D12Resource* resource, ID3D12Resource* unwrappedAlt) const noexcept
{
    if (!resource) return false;
    const bool purgedPlan = PurgeBindingPlanResource(resource, unwrappedAlt);
    auto* const ov = overflowDescriptorCachePtr_.load(std::memory_order_acquire);
    if (!ov) return purgedPlan;
    const bool profOn = PhaseProfileRuntimeEnabled();
    if (profOn) cpuMirrorStats_.xrayOvPurgeCalls.fetch_add(1ull, std::memory_order_relaxed);
    // Record (resource, unwrappedAlt) into the bounded purge ring with seq_cst fence BEFORE
    // scanning per-stripe lock-free Bloom filters. Concurrent fills for unrelated resources
    // see their own pointers absent from recentPurged and commit without aborting; concurrent
    // fills for THIS resource either see it in recentPurged and abort, or publish their Bloom
    // bit first so this scan visits and sweeps their stripe.
    const ID3D12Resource* const altPtr = (unwrappedAlt != nullptr && unwrappedAlt != resource) ? unwrappedAlt : nullptr;
    static_cast<void>(ov->RecordPurgedResource(resource, altPtr));
    uint64_t stripeMask[2]{0ull, 0ull};
    for (uint32_t s = 0u; s < OverflowDescriptorCache::kStripeCount; ++s) {
        const auto& stripe = ov->stripes[s];
        if (stripe.activeCount.load(std::memory_order_acquire) == 0u) continue;
        if (OverflowDescriptorCache::StripeBloomMayContain(stripe, resource) ||
            (altPtr != nullptr && OverflowDescriptorCache::StripeBloomMayContain(stripe, altPtr))) {
            stripeMask[s >> 6u] |= (uint64_t{1} << (s & 63u));
        }
    }
    if (stripeMask[0] == 0ull && stripeMask[1] == 0ull) {
        return purgedPlan;
    }
    const auto matchesPtr = [&](const ID3D12Resource* p) noexcept -> bool {
        return p != nullptr && (p == resource || (altPtr != nullptr && p == altPtr));
    };
    const bool purged = SweepOverflowCacheEntries(ov, [&](const OverflowDescriptorCache::Entry& e) noexcept {
        return matchesPtr(e.retainedRes.Get()) ||
               matchesPtr(e.retainedCounter.Get()) ||
               matchesPtr(e.extraRawShadowRes.Get()) ||
               matchesPtr(e.shadowEntry.shadowResource.Get()) ||
               matchesPtr(e.shadowEntry.sourceNativeResource.Get()) ||
               matchesPtr(e.rawTwinShadowEntry.shadowResource.Get()) ||
               matchesPtr(e.rawTwinShadowEntry.sourceNativeResource.Get());
    }, stripeMask, /*bumpSweepSeq=*/false, /*pendingRawOnly=*/false);
    if (purged && profOn) cpuMirrorStats_.xrayOvPurgeHits.fetch_add(1ull, std::memory_order_relaxed);
    return purged || purgedPlan;
}

namespace {

// Callers supply either one range or a sorted set of exact VA points.
// Never widen the span between disjoint points: unrelated templates survive.
bool IsReboundTitleVa(UINT64 va, std::span<const UINT64> titleVas, UINT64 titleSizeBytes) noexcept
{
    if (!va || titleVas.empty()) return false;
    if (titleSizeBytes != 0ull) {
        const UINT64 base = titleVas.front();
        return base && va >= base && va - base < titleSizeBytes;
    }
    return std::binary_search(titleVas.begin(), titleVas.end(), va);
}

bool HasReboundTitleVas(std::span<const UINT64> titleVas) noexcept
{
    return !titleVas.empty() && titleVas.back() != 0ull;
}

} // namespace

void ScarlettDescriptorBridge::InvalidateOverflowPendingContentIds(
    const std::unordered_set<uint32_t>& contentIds,
    std::span<const UINT64> titleVas, UINT64 titleSizeBytes) const noexcept
{
    const bool hasVas = HasReboundTitleVas(titleVas);
    if (contentIds.empty() && !hasVas) return;
    InvalidateBindingPlanPendingContentIds(contentIds, titleVas, titleSizeBytes);
    auto* const ov = overflowDescriptorCachePtr_.load(std::memory_order_acquire);
    if (!ov) return;
    static_cast<void>(SweepOverflowCacheEntries(ov, [&](const OverflowDescriptorCache::Entry& e) noexcept {
        if ((e.flags & OverflowDescriptorCache::kFlagIsPendingRaw) != 0u && !contentIds.empty()) {
            const uint32_t cid = static_cast<uint32_t>(e.key0 & 0xFFFFFFFFull);
            if (contentIds.find(cid) != contentIds.end()) return true;
        }
        return IsReboundTitleVa(e.titleVa, titleVas, titleSizeBytes);
    }, nullptr, /*bumpSweepSeq=*/true, /*pendingRawOnly=*/!hasVas));
}

void ScarlettDescriptorBridge::ClearOverflowDescriptorCache() const noexcept
{
    ClearBindingPlanCache();
    auto* const ov = overflowDescriptorCachePtr_.load(std::memory_order_acquire);
    if (!ov) return;
    static_cast<void>(SweepOverflowCacheEntries(ov, [](const OverflowDescriptorCache::Entry&) noexcept {
        return true;
    }, nullptr, /*bumpSweepSeq=*/true, /*pendingRawOnly=*/false));
}

auto ScarlettDescriptorBridge::EnsureBindingPlanCache() const noexcept -> DescriptorBindingPlanCache*
{
    if (auto* existing = bindingPlanCachePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    if (!device_) return nullptr;
    std::lock_guard<std::mutex> lock(bindingPlanCacheMutex_);
    if (auto* existing = bindingPlanCachePtr_.load(std::memory_order_acquire)) {
        return existing;
    }
    std::unique_ptr<DescriptorBindingPlanCache> created(new (std::nothrow) DescriptorBindingPlanCache());
    if (!created) return nullptr;
    const UINT inc = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (inc == 0u) return nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC mainDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        DescriptorBindingPlanCache::kPlanCount * DescriptorBindingPlanCache::kMaxPlanSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    const D3D12_DESCRIPTOR_HEAP_DESC scratchDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        DescriptorBindingPlanCache::kScratchTables * DescriptorBindingPlanCache::kMaxPlanSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    if (FAILED(device_->CreateDescriptorHeap(&mainDesc, IID_PPV_ARGS(created->stagingHeap.GetAddressOf()))) ||
        !created->stagingHeap ||
        FAILED(device_->CreateDescriptorHeap(&scratchDesc, IID_PPV_ARGS(created->scratchHeap.GetAddressOf()))) ||
        !created->scratchHeap) {
        return nullptr;
    }
    created->stagingStart = created->stagingHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    created->scratchStart = created->scratchHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (created->stagingStart == 0ull || created->scratchStart == 0ull) return nullptr;
    created->descIncrement = inc;
    created->preTags.reset(
        new (std::nothrow) std::atomic<uint64_t>[DescriptorBindingPlanCache::kPlanCount]{});
    created->setVictimToggle.reset(
        new (std::nothrow) uint8_t[DescriptorBindingPlanCache::kSetCount]{});
    created->entries.reset(
        new (std::nothrow) DescriptorBindingPlanCache::PlanEntry[DescriptorBindingPlanCache::kPlanCount]{});
    if (!created->preTags || !created->setVictimToggle || !created->entries) {
        return nullptr;
    }
    DescriptorBindingPlanCache* const raw = created.get();
    bindingPlanCache_ = std::move(created);
    bindingPlanCachePtr_.store(raw, std::memory_order_release);
    return raw;
}

template <typename PredFn>
bool ScarlettDescriptorBridge::SweepBindingPlanEntries(
    DescriptorBindingPlanCache* cache,
    PredFn&& predicate,
    uint64_t stripeMask,
    bool bumpSweepSeq,
    bool pendingRawOnly) noexcept
{
    if (!cache) return false;
    struct SweepGuard {
        DescriptorBindingPlanCache* ptr = nullptr;
        ~SweepGuard() noexcept {
            if (ptr) ptr->activeSweeps.fetch_sub(1u, std::memory_order_release);
        }
    } sweepGuard{};
    if (bumpSweepSeq) {
        cache->activeSweeps.fetch_add(1u, std::memory_order_seq_cst);
        cache->sweepSeq.fetch_add(1ull, std::memory_order_seq_cst);
        sweepGuard.ptr = cache;
    }
    using Cache = DescriptorBindingPlanCache;
    constexpr uint32_t kPlansPerStripe = Cache::kSetsPerStripe * Cache::kWays;
    bool purgedAny = false;
    std::vector<Cache::PlanEntry> retired;
    uint64_t bits = stripeMask;
    while (bits != 0ull) {
        const uint32_t s = static_cast<uint32_t>(std::countr_zero(bits));
        bits &= bits - 1ull;
        if (s >= Cache::kStripeCount) break;
        auto& stripe = cache->stripes[s];
        if (stripe.activeCount.load(std::memory_order_acquire) == 0u) continue;
        if (pendingRawOnly && stripe.pendingRawCount.load(std::memory_order_acquire) == 0u) continue;
        retired.clear();
        const uint32_t firstPlan = s * kPlansPerStripe;
        const uint32_t endPlan = firstPlan + kPlansPerStripe;
        bool removedAnyInStripe = false;
        {
            std::unique_lock<descriptor_bridge_detail::SrwLock> writeLock(stripe.lock);
            for (uint32_t p = firstPlan; p < endPlan; ++p) {
                auto& e = cache->entries[p];
                if ((e.flags & Cache::kFlagValid) == 0u) continue;
                if (!predicate(e)) continue;
                const bool wasPendingRaw = (e.flags & Cache::kFlagHasPendingRaw) != 0u;
                cache->preTags[p].store(0ull, std::memory_order_release);
                try {
                    retired.push_back(std::move(e));
                } catch (...) {
                    // Destroy outside lock if possible; fallback in place on OOM.
                }
                e = Cache::PlanEntry{};
                const uint32_t prev = stripe.activeCount.load(std::memory_order_relaxed);
                if (prev > 0u) stripe.activeCount.store(prev - 1u, std::memory_order_release);
                if (wasPendingRaw) {
                    const uint32_t prevPr = stripe.pendingRawCount.load(std::memory_order_relaxed);
                    if (prevPr > 0u) stripe.pendingRawCount.store(prevPr - 1u, std::memory_order_release);
                }
                removedAnyInStripe = true;
                purgedAny = true;
            }
            if (removedAnyInStripe) {
                cache->RebuildStripeBloomLocked(s);
            }
        }
        retired.clear();
    }
    return purgedAny;
}

bool ScarlettDescriptorBridge::PurgeBindingPlanResource(
    ID3D12Resource* resource, ID3D12Resource* unwrappedAlt) const noexcept
{
    if (!resource) return false;
    auto* const cache = bindingPlanCachePtr_.load(std::memory_order_acquire);
    if (!cache) return false;
    const ID3D12Resource* const altPtr =
        (unwrappedAlt != nullptr && unwrappedAlt != resource) ? unwrappedAlt : nullptr;
    static_cast<void>(cache->RecordPurgedResource(resource, altPtr));
    uint64_t stripeMask = 0ull;
    for (uint32_t s = 0u; s < DescriptorBindingPlanCache::kStripeCount; ++s) {
        const auto& stripe = cache->stripes[s];
        if (stripe.activeCount.load(std::memory_order_acquire) == 0u) continue;
        if (DescriptorBindingPlanCache::StripeBloomMayContain(stripe, resource) ||
            (altPtr != nullptr && DescriptorBindingPlanCache::StripeBloomMayContain(stripe, altPtr))) {
            stripeMask |= (uint64_t{1} << s);
        }
    }
    if (stripeMask == 0ull) return false;
    const auto matchesPtr = [&](const ID3D12Resource* p) noexcept -> bool {
        return p != nullptr && (p == resource || (altPtr != nullptr && p == altPtr));
    };
    return SweepBindingPlanEntries(cache, [&](const DescriptorBindingPlanCache::PlanEntry& e) noexcept {
        for (const auto& r : e.retainedResources) {
            if (matchesPtr(r.Get())) return true;
        }
        return false;
    }, stripeMask, /*bumpSweepSeq=*/false, /*pendingRawOnly=*/false);
}

void ScarlettDescriptorBridge::InvalidateBindingPlanPendingContentIds(
    const std::unordered_set<uint32_t>& contentIds,
    std::span<const UINT64> titleVas, UINT64 titleSizeBytes) const noexcept
{
    auto* const cache = bindingPlanCachePtr_.load(std::memory_order_acquire);
    const bool hasVas = HasReboundTitleVas(titleVas);
    if (!cache || (contentIds.empty() && !hasVas)) return;
    static_cast<void>(SweepBindingPlanEntries(cache, [&](const DescriptorBindingPlanCache::PlanEntry& e) noexcept {
        if ((e.flags & DescriptorBindingPlanCache::kFlagHasPendingRaw) != 0u && !contentIds.empty()) {
            for (const auto& k : e.stableSlotKeys) {
                if ((k.w2 >> 56u) == 4u) {
                    const uint32_t cid = static_cast<uint32_t>(k.w0 >> 32u);
                    if (cid != 0u && contentIds.find(cid) != contentIds.end()) return true;
                }
            }
        }
        if (hasVas) {
            for (const uint64_t va : e.viewAddrs) {
                if (IsReboundTitleVa(va, titleVas, titleSizeBytes)) return true;
            }
            for (const auto& pub : e.pendingRawPublications) {
                if (IsReboundTitleVa(pub.titleVa, titleVas, titleSizeBytes)) return true;
            }
        }
        return false;
    }, ~0ull, /*bumpSweepSeq=*/true, /*pendingRawOnly=*/!hasVas));
}

void ScarlettDescriptorBridge::ClearBindingPlanCache() const noexcept
{
    auto* const cache = bindingPlanCachePtr_.load(std::memory_order_acquire);
    if (!cache) return;
    static_cast<void>(SweepBindingPlanEntries(cache, [](const DescriptorBindingPlanCache::PlanEntry&) noexcept {
        return true;
    }, ~0ull, /*bumpSweepSeq=*/true, /*pendingRawOnly=*/false));
}

// --- Heap lifecycle and non-trivial metadata helpers ---

void ScarlettDescriptorBridge::Heap::PublishMirrorRoProofsLocked() const noexcept
{
    const UINT count = static_cast<UINT>(mirrorRoBlocks_.size());
    if (count == 0u || mirrorRoBasePage_ == 0ull) {
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        mirrorRoBlockCountAtomic_.store(0u, std::memory_order_release);
        mirrorRoBasePageAtomic_.store(0ull, std::memory_order_release);
        mirrorRoProofsPtr_.store(nullptr, std::memory_order_release);
        if (mirrorRoProofs_) {
            for (UINT bi = 0u; bi < mirrorRoProofsCapacity_; ++bi) {
                auto& dst = mirrorRoProofs_[bi];
                const uint64_t curVer = dst.ver.load(std::memory_order_relaxed);
                dst.ver.store(curVer + 1ull, std::memory_order_release);
                dst.armedKind.store(0u, std::memory_order_relaxed);
                dst.roEpoch.store(0ull, std::memory_order_relaxed);
                dst.ver.store(curVer + 2ull, std::memory_order_release);
            }
        }
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
        return;
    }
    AtomicRoBlockProof* proofs = mirrorRoProofs_.get();
    const UINT prevCount = mirrorRoBlockCountAtomic_.load(std::memory_order_relaxed);
    const uint64_t prevBase = mirrorRoBasePageAtomic_.load(std::memory_order_relaxed);
    const bool geometryChanged = (mirrorRoProofsPtr_.load(std::memory_order_relaxed) == nullptr) ||
        (prevCount != count) || (prevBase != mirrorRoBasePage_);
    if (!proofs || mirrorRoProofsCapacity_ < count) {
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        mirrorRoBlockCountAtomic_.store(0u, std::memory_order_release);
        mirrorRoBasePageAtomic_.store(0ull, std::memory_order_release);
        mirrorRoProofsPtr_.store(nullptr, std::memory_order_release);
        std::unique_ptr<AtomicRoBlockProof[]> created(new (std::nothrow) AtomicRoBlockProof[count]);
        if (!created) {
            mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
            return;
        }
        if (mirrorRoProofs_) {
            try {
                retiredMirrorRoProofs_.push_back(std::move(mirrorRoProofs_));
            } catch (...) {
                // Keep existing buffer alive until Heap destruction rather than risking UAF.
                mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
                return;
            }
        }
        proofs = created.get();
        mirrorRoProofs_ = std::move(created);
        mirrorRoProofsCapacity_ = count;
        for (UINT bi = 0u; bi < count; ++bi) {
            const auto& blk = mirrorRoBlocks_[bi];
            auto& dst = proofs[bi];
            dst.primaryPage.store(blk.primaryPage, std::memory_order_relaxed);
            dst.peerPage.store(blk.peerPage, std::memory_order_relaxed);
            dst.roEpoch.store(blk.roEpoch, std::memory_order_relaxed);
            dst.privateAllocBase.store(blk.privateAllocBase, std::memory_order_relaxed);
            dst.secEpochExpectedSum.store(blk.secEpochExpectedSum, std::memory_order_relaxed);
            dst.secEpochMappingGen.store(blk.secEpochMappingGen, std::memory_order_relaxed);
            dst.secEpochSlotId.store(blk.secEpochSlotId, std::memory_order_relaxed);
            dst.secEpochFirstChunk.store(blk.secEpochFirstChunk, std::memory_order_relaxed);
            dst.secEpochChunkCount.store(blk.secEpochChunkCount, std::memory_order_relaxed);
            dst.pfnSlot.store(blk.pfnSlot, std::memory_order_relaxed);
            dst.armedKind.store(static_cast<uint32_t>(blk.armed), std::memory_order_relaxed);
            dst.ver.store(2ull, std::memory_order_relaxed);
        }
        mirrorRoBasePageAtomic_.store(mirrorRoBasePage_, std::memory_order_release);
        mirrorRoBlockCountAtomic_.store(count, std::memory_order_release);
        mirrorRoProofsPtr_.store(proofs, std::memory_order_release);
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
        return;
    }
    if (geometryChanged) {
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        mirrorRoBlockCountAtomic_.store(0u, std::memory_order_release);
        mirrorRoBasePageAtomic_.store(0ull, std::memory_order_release);
        mirrorRoProofsPtr_.store(nullptr, std::memory_order_release);
    }
    for (UINT bi = 0u; bi < count; ++bi) {
        const auto& blk = mirrorRoBlocks_[bi];
        auto& dst = proofs[bi];
        const uint32_t prevKind = dst.armedKind.load(std::memory_order_relaxed);
        const uint32_t nextKind = static_cast<uint32_t>(blk.armed);
        if (!geometryChanged && prevKind == nextKind &&
            (nextKind == 0u ||
             (dst.roEpoch.load(std::memory_order_relaxed) == blk.roEpoch &&
              dst.primaryPage.load(std::memory_order_relaxed) == blk.primaryPage &&
              dst.peerPage.load(std::memory_order_relaxed) == blk.peerPage &&
              dst.privateAllocBase.load(std::memory_order_relaxed) == blk.privateAllocBase &&
              dst.secEpochSlotId.load(std::memory_order_relaxed) == blk.secEpochSlotId &&
              dst.secEpochFirstChunk.load(std::memory_order_relaxed) == blk.secEpochFirstChunk &&
              dst.secEpochChunkCount.load(std::memory_order_relaxed) == blk.secEpochChunkCount &&
              dst.secEpochExpectedSum.load(std::memory_order_relaxed) == blk.secEpochExpectedSum &&
              dst.secEpochMappingGen.load(std::memory_order_relaxed) == blk.secEpochMappingGen &&
              dst.pfnSlot.load(std::memory_order_relaxed) == blk.pfnSlot))) {
            continue;
        }
        const uint64_t curVer = dst.ver.load(std::memory_order_relaxed);
        dst.ver.store(curVer + 1ull, std::memory_order_release);
        dst.primaryPage.store(blk.primaryPage, std::memory_order_relaxed);
        dst.peerPage.store(blk.peerPage, std::memory_order_relaxed);
        dst.roEpoch.store(blk.roEpoch, std::memory_order_relaxed);
        dst.privateAllocBase.store(blk.privateAllocBase, std::memory_order_relaxed);
        dst.secEpochExpectedSum.store(blk.secEpochExpectedSum, std::memory_order_relaxed);
        dst.secEpochMappingGen.store(blk.secEpochMappingGen, std::memory_order_relaxed);
        dst.secEpochSlotId.store(blk.secEpochSlotId, std::memory_order_relaxed);
        dst.secEpochFirstChunk.store(blk.secEpochFirstChunk, std::memory_order_relaxed);
        dst.secEpochChunkCount.store(blk.secEpochChunkCount, std::memory_order_relaxed);
        dst.pfnSlot.store(blk.pfnSlot, std::memory_order_relaxed);
        dst.armedKind.store(nextKind, std::memory_order_relaxed);
        dst.ver.store(curVer + 2ull, std::memory_order_release);
    }
    if (geometryChanged) {
        mirrorRoBasePageAtomic_.store(mirrorRoBasePage_, std::memory_order_release);
        mirrorRoBlockCountAtomic_.store(count, std::memory_order_release);
        mirrorRoProofsPtr_.store(proofs, std::memory_order_release);
        mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
    }
}

auto ScarlettDescriptorBridge::Heap::SnapshotRangeRoProof(UINT startSlot, UINT count) const noexcept -> RangeRoProof
{
    RangeRoProof out{};
    if (!mirrorXboxCpu_) {
        out.valid = 2u;
        return out;
    }
    if (count == 0u || !mirrorRangeValidated_ || cpuRanges_[0].increment != sizeof(CpuMirrorToken) ||
        startSlot >= cpuRanges_[0].count || count > cpuRanges_[0].count - startSlot) {
        return out;
    }
    const uint64_t disarmEpoch = mirrorRoDisarmEpoch_.load(std::memory_order_acquire);
    if ((disarmEpoch & 1ull) != 0ull) {
        return out;
    }
    const AtomicRoBlockProof* const proofs = mirrorRoProofsPtr_.load(std::memory_order_acquire);
    const uint64_t roBase = mirrorRoBasePageAtomic_.load(std::memory_order_acquire);
    const UINT blockCount = mirrorRoBlockCountAtomic_.load(std::memory_order_acquire);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (mirrorRoDisarmEpoch_.load(std::memory_order_relaxed) != disarmEpoch) {
        return out;
    }
    if (!proofs || roBase == 0ull || blockCount == 0u) {
        return out;
    }
    const uint64_t startAddr = cpuRanges_[0].At(startSlot);
    const uint64_t endAddrExcl = startAddr + uint64_t{count} * sizeof(CpuMirrorToken);
    const uint64_t roEndExcl = roBase + (uint64_t{blockCount} << 16u);
    if (startAddr < roBase || endAddrExcl > roEndExcl || endAddrExcl <= startAddr) {
        return out;
    }
    const UINT b0 = static_cast<UINT>((startAddr - roBase) >> 16u);
    const UINT b1 = static_cast<UINT>(((endAddrExcl - 1ull) - roBase) >> 16u);
    if (b1 >= blockCount || b1 > b0 + 1u) {
        return out;
    }
    const auto readBlock = [&](UINT bi, uint64_t& outVer, uint8_t& kind, uint64_t& page, uint64_t& peerOrPrivBase,
                               uint32_t& pfnSlot, uint64_t& roEpoch, RoBlockSecEpoch& outSec) noexcept -> bool {
        const auto& src = proofs[bi];
        const uint64_t v1 = src.ver.load(std::memory_order_acquire);
        if (v1 == 0ull || (v1 & 1ull) != 0ull) return false;
        const uint32_t ak = src.armedKind.load(std::memory_order_relaxed);
        if (ak != 1u && ak != 2u) return false;
        page = src.primaryPage.load(std::memory_order_relaxed);
        const uint64_t peer = src.peerPage.load(std::memory_order_relaxed);
        const uint64_t privBase = src.privateAllocBase.load(std::memory_order_relaxed);
        roEpoch = src.roEpoch.load(std::memory_order_relaxed);
        pfnSlot = src.pfnSlot.load(std::memory_order_relaxed);
        outSec.expectedSum = src.secEpochExpectedSum.load(std::memory_order_relaxed);
        outSec.mappingGen = src.secEpochMappingGen.load(std::memory_order_relaxed);
        outSec.slotId = src.secEpochSlotId.load(std::memory_order_relaxed);
        outSec.firstChunk = src.secEpochFirstChunk.load(std::memory_order_relaxed);
        outSec.chunkCount = src.secEpochChunkCount.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (src.ver.load(std::memory_order_relaxed) != v1) return false;
        outVer = v1;
        kind = static_cast<uint8_t>(ak);
        peerOrPrivBase = (ak == 2u) ? privBase : peer;
        if (ak == 2u && privBase == 0ull) return false;
        return page >= 0x10000ull && roEpoch != 0ull;
    };
    out.disarmEpoch = disarmEpoch;
    out.xmemGen = mapped_identity::MappingGeneration();
    out.block0Idx = b0;
    if (!readBlock(b0, out.block0Ver, out.block0Kind, out.block0Page, out.block0PeerOrPrivBase,
                   out.block0PfnSlot, out.block0Epoch, out.block0Sec)) {
        return RangeRoProof{};
    }
    if (b1 != b0) {
        out.block1Idx = b1;
        if (!readBlock(b1, out.block1Ver, out.block1Kind, out.block1Page, out.block1PeerOrPrivBase,
                       out.block1PfnSlot, out.block1Epoch, out.block1Sec)) {
            return RangeRoProof{};
        }
    }
    out.valid = 1u;
    if (!VerifyRangeRoProof(out)) {
        return RangeRoProof{};
    }
    return out;
}

bool ScarlettDescriptorBridge::Heap::VerifyRangeRoProof(
    const RangeRoProof& proof, uint8_t* outFailReason) const noexcept
{
    const auto fail = [&](RoProofFailReason r) noexcept -> bool {
        if (outFailReason) *outFailReason = static_cast<uint8_t>(r);
        return false;
    };
    if (outFailReason) *outFailReason = static_cast<uint8_t>(kRoFailNone);
    if (proof.valid == 2u) {
        return true;
    }
    if (proof.valid != 1u) {
        return fail(kRoFailUnarmed);
    }
    if (mirrorRoDisarmEpoch_.load(std::memory_order_acquire) != proof.disarmEpoch) {
        return fail(kRoFailGeom);
    }
    const AtomicRoBlockProof* const proofs = mirrorRoProofsPtr_.load(std::memory_order_acquire);
    const UINT blockCount = mirrorRoBlockCountAtomic_.load(std::memory_order_acquire);
    if (!proofs || proof.block0Idx >= blockCount ||
        proofs[proof.block0Idx].ver.load(std::memory_order_acquire) != proof.block0Ver) {
        return fail(kRoFailBlockVer);
    }
    if (proof.block1Kind != 0u &&
        (proof.block1Idx >= blockCount ||
         proofs[proof.block1Idx].ver.load(std::memory_order_acquire) != proof.block1Ver)) {
        return fail(kRoFailBlockVer);
    }
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    bool xmemGenLoaded = false;
    uint64_t curXmemGen = 0ull;
    const auto checkBlock = [&](uint8_t kind, uint64_t page, uint64_t peerOrPrivBase,
                                uint32_t pfnSlot, uint64_t roEpoch,
                                const RoBlockSecEpoch& sec) noexcept -> RoProofFailReason {
        if (kind == 1u) {
            if (!xmemGenLoaded) {
                curXmemGen = mapped_identity::MappingGeneration();
                xmemGenLoaded = true;
            }
            if (curXmemGen != proof.xmemGen) {
                if (sec.slotId == 0u || sec.chunkCount == 0u) {
                    return kRoFailXmem;
                }
                descriptor_xmem_detail::MirrorXMemSectionRangeEpoch tok{};
                tok.sectionSlotId = sec.slotId;
                tok.firstChunk = sec.firstChunk;
                tok.chunkCount = sec.chunkCount;
                tok.expectedEpochSum = sec.expectedSum;
                tok.mappingGen = sec.mappingGen;
                if (!descriptor_xmem_detail::IsMirrorXMemSectionRangeUnchanged(tok)) {
                    return kRoFailXmem;
                }
            }
            if (!roGuard.IsPageStillClean(page, pfnSlot, roEpoch)) return kRoFailPageFault;
            if (peerOrPrivBase >= 0x10000ull && !roGuard.IsPageStillClean(peerOrPrivBase, pfnSlot, roEpoch)) {
                return kRoFailPageFault;
            }
            return kRoFailNone;
        }
        if (kind == 2u) {
            return roGuard.IsPrivatePageStillClean(page, peerOrPrivBase, roEpoch)
                ? kRoFailNone : kRoFailPageFault;
        }
        return kRoFailUnarmed;
    };
    if (const auto r0 = checkBlock(proof.block0Kind, proof.block0Page, proof.block0PeerOrPrivBase,
                                   proof.block0PfnSlot, proof.block0Epoch, proof.block0Sec);
        r0 != kRoFailNone) {
        return fail(r0);
    }
    if (proof.block1Kind != 0u) {
        if (const auto r1 = checkBlock(proof.block1Kind, proof.block1Page, proof.block1PeerOrPrivBase,
                                       proof.block1PfnSlot, proof.block1Epoch, proof.block1Sec);
            r1 != kRoFailNone) {
            return fail(r1);
        }
    }
    if (proofs[proof.block0Idx].ver.load(std::memory_order_acquire) != proof.block0Ver ||
        (proof.block1Kind != 0u &&
         proofs[proof.block1Idx].ver.load(std::memory_order_acquire) != proof.block1Ver)) {
        return fail(kRoFailBlockVer);
    }
    if (mirrorRoDisarmEpoch_.load(std::memory_order_acquire) != proof.disarmEpoch) {
        return fail(kRoFailGeom);
    }
    return true;
}

void ScarlettDescriptorBridge::Heap::DisarmMirrorRoGuardLocked() const noexcept
{
    mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
    mirrorRoBlockCountAtomic_.store(0u, std::memory_order_release);
    mirrorRoBasePageAtomic_.store(0ull, std::memory_order_release);
    mirrorRoProofsPtr_.store(nullptr, std::memory_order_release);
    if (!mirrorRoBlocks_.empty() && !pool_core::IsProcessShuttingDown()) {
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        constexpr uint64_t kRoPageBytes = 65536ull;
        for (auto& blk : mirrorRoBlocks_) {
            if (blk.armed == 0u) {
                continue;
            }
            if (blk.primaryPage >= 0x10000ull) {
                roGuard.DisarmRange(blk.primaryPage, kRoPageBytes);
            }
            if (blk.peerPage >= 0x10000ull && blk.peerPage != blk.primaryPage) {
                roGuard.DisarmRange(blk.peerPage, kRoPageBytes);
            }
            blk.armed = 0u;
        }
    }
    mirrorRoBlocks_.clear();
    mirrorRoUnarmedIndices_.clear();
    mirrorRoArmedFailIndices_.clear();
    mirrorRoArmedDefIndices_.clear();
    mirrorRoSummaryValid_ = false;
    mirrorRoBasePage_ = 0ull;
    mirrorRoArmedCount_ = 0ull;
    mirrorRoFirstArmedPage_ = 0ull;
    mirrorRoLastArmedPage_ = 0ull;
    mirrorRoPeerFirstPage_ = 0ull;
    mirrorRoPeerLastPage_ = 0ull;
    mirrorRoVerifiedXmemGen_ = 0ull;
    mirrorRoWholeEpochFailed_ = false;
    mirrorRoForceDirtyBitsPtr_.store(nullptr, std::memory_order_release);
    mirrorRoForceDirtyBits_.reset();
    mirrorRoForceDirtyWords_ = 0u;
    if (mirrorRoProofs_) {
        for (UINT bi = 0u; bi < mirrorRoProofsCapacity_; ++bi) {
            auto& dst = mirrorRoProofs_[bi];
            const uint64_t curVer = dst.ver.load(std::memory_order_relaxed);
            dst.ver.store(curVer + 1ull, std::memory_order_release);
            dst.armedKind.store(0u, std::memory_order_relaxed);
            dst.roEpoch.store(0ull, std::memory_order_relaxed);
            dst.ver.store(curVer + 2ull, std::memory_order_release);
        }
    }
    mirrorRoDisarmEpoch_.fetch_add(1ull, std::memory_order_release);
}

void ScarlettDescriptorBridge::Heap::DisarmCbvRoGuardLocked() const noexcept
{
    constexpr uint64_t kRoPageBytes = 65536ull;
    if (!cbvRoPages_.empty() && cbvRoArmedCount_ > 0ull && !pool_core::IsProcessShuttingDown()) {
        auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
        for (auto& kv : cbvRoPages_) {
            auto& blk = kv.second;
            if (blk.armed == 0u) continue;
            if (blk.primaryPage >= 0x10000ull) {
                roGuard.DisarmRange(blk.primaryPage, kRoPageBytes);
            }
            if (blk.peerPage >= 0x10000ull && blk.peerPage != blk.primaryPage) {
                roGuard.DisarmRange(blk.peerPage, kRoPageBytes);
            }
            blk.armed = 0u;
        }
    }
    cbvRoPages_.clear();
    cbvSlotCache_.clear();
    cbvUnarmedSlotIndices_.clear();
    cbvSlotCacheTopologyEpoch_ = 0ull;
    cbvSlotCacheXmemGen_ = 0ull;
    cbvRoArmedCount_ = 0ull;
    cbvRoXmemArmedCount_ = 0ull;
    cbvRoFirstArmedPage_ = 0ull;
    cbvRoLastArmedPage_ = 0ull;
    cbvRoPeerFirstPage_ = 0ull;
    cbvRoPeerLastPage_ = 0ull;
    cbvRoVerifiedXmemGen_ = 0ull;
    cbvRoActiveFlag_.store(0u, std::memory_order_release);
}

ScarlettDescriptorBridge::Heap::~Heap()
{
    if (owner_) owner_->Unregister(this);
    if (dynamicPool_) DetachFrameTablePool(*dynamicPool_);
    {
        std::lock_guard<std::mutex> roLock(mirrorRoMutex_);
        DisarmMirrorRoGuardLocked();
    }
    {
        std::lock_guard<std::mutex> cbvLock(cbvRoMutex_);
        DisarmCbvRoGuardLocked();
    }
    if (liveStrideBuffer_ && liveStrideMapped_.load(std::memory_order_acquire) != nullptr) {
        std::unique_lock<std::mutex> strideLock;
        if (dynamicPool_) {
            strideLock = std::unique_lock<std::mutex>(dynamicPool_->strideMapMutex);
            dynamicPool_->liveStrideMapped.store(nullptr, std::memory_order_release);
        }
        liveStrideMapped_.store(nullptr, std::memory_order_release);
        liveStrideBuffer_->Unmap(0u, nullptr);
    }
    if (liveViewAddressBuffer_) {
        liveViewAddressReady_.store(false, std::memory_order_release);
        uint64_t* const mappedVa = liveViewAddressMapped_.exchange(nullptr, std::memory_order_acq_rel);
        pool_core::SafeUnmapIfSoleOwner(liveViewAddressBuffer_.Get(), mappedVa);
        pool_core::SafeReleaseComOnTeardown(liveViewAddressBuffer_);
    }
    if (pendingRawPages_) {
        for (UINT p = 0u; p < pendingRawPageCount_; ++p) {
            delete[] pendingRawPages_[p].exchange(nullptr, std::memory_order_acq_rel);
        }
    }
}

HRESULT ScarlettDescriptorBridge::Heap::ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                   bool requireInitialized) const
{
    out = {};
    if (!visible_) return E_NOTIMPL;
    UINT index = 0u;
    for (const auto& range : gpuRanges_) {
        if (range.Index(handle, count, index) && index < VisibleCount() && count <= VisibleCount() - index) {
            if (requireInitialized && !GpuInitialized(*this, index, count)) return E_NOTIMPL;
            out.ptr = gpuRanges_[1].At(index);
            return S_OK;
        }
    }
    return E_INVALIDARG;
}

void ScarlettDescriptorBridge::Heap::SetPendingRawDirty(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) return;
    BumpTableMutationGen(index, 1u);
    const uint64_t bit = uint64_t{1} << (index & 63u);
    const uint64_t prev = pendingRawDirtyBits_[word].fetch_or(bit, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(pendingRawDirtyL0Bits_.get(), pendingRawDirtyL0WordCount_, word);
    if ((prev & bit) == 0ull) {
        pendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
        if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
            directVisiblePendingRawDirtyCount_.fetch_add(1ull, std::memory_order_release);
            shaderVisibleDirtyCounter_->fetch_add(1ull, std::memory_order_release);
        }
    }
    if (visibleWorkEpochs_ && index < DirectVisibleCount()) {
        visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
    }
}

bool ScarlettDescriptorBridge::Heap::ClearPendingRawDirty(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_) return false;
    const uint64_t bit = uint64_t{1} << (index & 63u);
    if ((pendingRawDirtyBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) return false;
    const uint64_t prev = pendingRawDirtyBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
    if ((prev & bit) == 0ull) return false;
    pendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
    if (shaderVisibleDirtyCounter_ != nullptr && index < DirectVisibleCount()) {
        directVisiblePendingRawDirtyCount_.fetch_sub(1ull, std::memory_order_release);
        shaderVisibleDirtyCounter_->fetch_sub(1ull, std::memory_order_release);
    }
    if ((prev & ~bit) == 0ull) {
        descriptor_bridge_detail::PruneDirtyWord(pendingRawDirtyL0Bits_.get(),
            pendingRawDirtyL0WordCount_, word, pendingRawDirtyBits_[word]);
    }
    return true;
}

void ScarlettDescriptorBridge::Heap::SetDeferredTexPending(UINT index) const noexcept
{
    const UINT word = index >> 6u;
    if (index >= DirectVisibleCount() || !deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) return;
    const uint64_t bit = uint64_t{1} << (index & 63u);
    const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bit, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_, word);
    if ((prev & bit) == 0ull) {
        deferredTexPendingCount_.fetch_add(1ull, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_) shaderVisibleDeferredTexCounter_->fetch_add(1ull, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::Heap::ClearDeferredTexPending(UINT index) const noexcept
{
    if (deferredTexNoAccessCount_.load(std::memory_order_acquire) != 0ull) {
        ClearDeferredTexNoAccess(index);
    }
    const UINT word = index >> 6u;
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_) return;
    const uint64_t bit = uint64_t{1} << (index & 63u);
    if ((deferredTexPendingBits_[word].load(std::memory_order_relaxed) & bit) == 0ull) return;
    const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
    if ((prev & bit) == 0ull) return;
    deferredTexPendingCount_.fetch_sub(1ull, std::memory_order_release);
    if (shaderVisibleDeferredTexCounter_) shaderVisibleDeferredTexCounter_->fetch_sub(1ull, std::memory_order_release);
    if ((prev & ~bit) == 0ull) {
        descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(),
            deferredTexPendingL0WordCount_, word, deferredTexPendingBits_[word]);
    }
}

uint64_t ScarlettDescriptorBridge::Heap::ClaimDeferredTexPendingWord(UINT word, uint64_t mask) const noexcept
{
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || mask == 0ull) return 0ull;
    const uint64_t cur = deferredTexPendingBits_[word].load(std::memory_order_acquire);
    if ((cur & mask) == 0ull) {
        if (cur == 0ull) {
            descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(),
                deferredTexPendingL0WordCount_, word, deferredTexPendingBits_[word]);
        }
        return 0ull;
    }
    const uint64_t prev = deferredTexPendingBits_[word].fetch_and(~mask, std::memory_order_acq_rel);
    const uint64_t claimed = prev & mask;
    if (claimed != 0ull) {
        const uint64_t cleared = static_cast<uint64_t>(std::popcount(claimed));
        deferredTexPendingCount_.fetch_sub(cleared, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_) shaderVisibleDeferredTexCounter_->fetch_sub(cleared, std::memory_order_release);
    }
    if ((prev & ~mask) == 0ull) {
        descriptor_bridge_detail::PruneDirtyWord(deferredTexPendingL0Bits_.get(),
            deferredTexPendingL0WordCount_, word, deferredTexPendingBits_[word]);
    }
    return claimed;
}

void ScarlettDescriptorBridge::Heap::RestoreDeferredTexPendingBits(UINT word, uint64_t bits) const noexcept
{
    const UINT directSlots = DirectVisibleCount();
    const UINT wordBase = word << 6u;
    if (!deferredTexPendingBits_ || word >= deferredTexPendingWordCount_ || bits == 0ull || wordBase >= directSlots) return;
    const UINT rem = directSlots - wordBase;
    bits &= (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
    if (bits == 0ull) return;
    const uint64_t prev = deferredTexPendingBits_[word].fetch_or(bits, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(deferredTexPendingL0Bits_.get(), deferredTexPendingL0WordCount_, word);
    const uint64_t added = static_cast<uint64_t>(std::popcount(bits & ~prev));
    if (added != 0ull) {
        deferredTexPendingCount_.fetch_add(added, std::memory_order_release);
        if (shaderVisibleDeferredTexCounter_) shaderVisibleDeferredTexCounter_->fetch_add(added, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::Heap::SetDeferredTexNoAccess(UINT index) const noexcept
{
    const UINT directSlots = DirectVisibleCount();
    if (index >= directSlots) return;
    const UINT word = index >> 6u;
    std::atomic<uint64_t>* bits = deferredTexNoAccessBitsPtr_.load(std::memory_order_acquire);
    std::atomic<uint64_t>* l0Bits = deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire);
    if (!bits || !l0Bits) {
        std::lock_guard<std::mutex> allocLock(deferredTexNoAccessAllocMutex_);
        bits = deferredTexNoAccessBitsPtr_.load(std::memory_order_acquire);
        l0Bits = deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire);
        if (!bits || !l0Bits) {
            const UINT words = (directSlots + 63u) >> 6u;
            const UINT l0Words = (words + 63u) >> 6u;
            std::unique_ptr<std::atomic<uint64_t>[]> createdBits(new (std::nothrow) std::atomic<uint64_t>[words]{});
            std::unique_ptr<std::atomic<uint64_t>[]> createdL0(new (std::nothrow) std::atomic<uint64_t>[l0Words]{});
            if (!createdBits || !createdL0) return;
            deferredTexNoAccessWordCount_ = words;
            deferredTexNoAccessL0WordCount_ = l0Words;
            deferredTexNoAccessBits_ = std::move(createdBits);
            deferredTexNoAccessL0Bits_ = std::move(createdL0);
            bits = deferredTexNoAccessBits_.get();
            l0Bits = deferredTexNoAccessL0Bits_.get();
            deferredTexNoAccessBitsPtr_.store(bits, std::memory_order_release);
            deferredTexNoAccessL0BitsPtr_.store(l0Bits, std::memory_order_release);
        }
    }
    if (word >= deferredTexNoAccessWordCount_) return;
    const uint64_t bit = uint64_t{1} << (index & 63u);
    const uint64_t prev = bits[word].fetch_or(bit, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(l0Bits, deferredTexNoAccessL0WordCount_, word);
    if ((prev & bit) == 0ull) {
        deferredTexNoAccessCount_.fetch_add(1ull, std::memory_order_release);
        if (shaderVisibleDeferredTexNoAccessCounter_) {
            shaderVisibleDeferredTexNoAccessCounter_->fetch_add(1ull, std::memory_order_release);
        }
    }
}

void ScarlettDescriptorBridge::Heap::ClearDeferredTexNoAccess(UINT index) const noexcept
{
    std::atomic<uint64_t>* const bits = deferredTexNoAccessBitsPtr_.load(std::memory_order_acquire);
    const UINT word = index >> 6u;
    if (!bits || word >= deferredTexNoAccessWordCount_) return;
    const uint64_t bit = uint64_t{1} << (index & 63u);
    if ((bits[word].load(std::memory_order_acquire) & bit) == 0ull) return;
    const uint64_t prev = bits[word].fetch_and(~bit, std::memory_order_acq_rel);
    if ((prev & bit) == 0ull) return;
    deferredTexNoAccessCount_.fetch_sub(1ull, std::memory_order_release);
    if (shaderVisibleDeferredTexNoAccessCounter_) {
        shaderVisibleDeferredTexNoAccessCounter_->fetch_sub(1ull, std::memory_order_release);
    }
    if ((prev & ~bit) == 0ull) {
        if (auto* const l0Bits = deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire)) {
            descriptor_bridge_detail::PruneDirtyWord(
                l0Bits, deferredTexNoAccessL0WordCount_, word, bits[word]);
        }
    }
}

uint64_t ScarlettDescriptorBridge::Heap::ClaimDeferredTexNoAccessWord(UINT word, uint64_t mask) const noexcept
{
    std::atomic<uint64_t>* const bits = deferredTexNoAccessBitsPtr_.load(std::memory_order_acquire);
    std::atomic<uint64_t>* const l0Bits = deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire);
    if (!bits || !l0Bits || word >= deferredTexNoAccessWordCount_ || mask == 0ull) return 0ull;
    const uint64_t cur = bits[word].load(std::memory_order_acquire);
    if ((cur & mask) == 0ull) {
        if (cur == 0ull) {
            descriptor_bridge_detail::PruneDirtyWord(
                l0Bits, deferredTexNoAccessL0WordCount_, word, bits[word]);
        }
        return 0ull;
    }
    const uint64_t prev = bits[word].fetch_and(~mask, std::memory_order_acq_rel);
    const uint64_t claimed = prev & mask;
    if (claimed != 0ull) {
        const uint64_t cleared = static_cast<uint64_t>(std::popcount(claimed));
        deferredTexNoAccessCount_.fetch_sub(cleared, std::memory_order_release);
        if (shaderVisibleDeferredTexNoAccessCounter_) {
            shaderVisibleDeferredTexNoAccessCounter_->fetch_sub(cleared, std::memory_order_release);
        }
    }
    if ((prev & ~mask) == 0ull) {
        descriptor_bridge_detail::PruneDirtyWord(
            l0Bits, deferredTexNoAccessL0WordCount_, word, bits[word]);
    }
    return claimed;
}

void ScarlettDescriptorBridge::Heap::RestoreDeferredTexNoAccessBits(UINT word, uint64_t restoreBits) const noexcept
{
    const UINT directSlots = DirectVisibleCount();
    const UINT wordBase = word << 6u;
    std::atomic<uint64_t>* const bits = deferredTexNoAccessBitsPtr_.load(std::memory_order_acquire);
    std::atomic<uint64_t>* const l0Bits = deferredTexNoAccessL0BitsPtr_.load(std::memory_order_acquire);
    if (!bits || !l0Bits || word >= deferredTexNoAccessWordCount_ || restoreBits == 0ull || wordBase >= directSlots) {
        return;
    }
    const UINT rem = directSlots - wordBase;
    restoreBits &= (rem >= 64u) ? ~0ull : ((uint64_t{1} << rem) - 1ull);
    if (restoreBits == 0ull) return;
    const uint64_t prev = bits[word].fetch_or(restoreBits, std::memory_order_acq_rel);
    descriptor_bridge_detail::PublishDirtyWord(l0Bits, deferredTexNoAccessL0WordCount_, word);
    const uint64_t added = static_cast<uint64_t>(std::popcount(restoreBits & ~prev));
    if (added != 0ull) {
        deferredTexNoAccessCount_.fetch_add(added, std::memory_order_release);
        if (shaderVisibleDeferredTexNoAccessCounter_) {
            shaderVisibleDeferredTexNoAccessCounter_->fetch_add(added, std::memory_order_release);
        }
    }
}

auto ScarlettDescriptorBridge::Heap::EnsurePendingRawSlot(UINT index) const noexcept -> PendingRawSlot*
{
    const UINT pageIdx = index >> kPendingPageShift;
    if (!pendingRawPages_ || pageIdx >= pendingRawPageCount_) return nullptr;
    PendingRawSlot* page = pendingRawPages_[pageIdx].load(std::memory_order_acquire);
    if (!page) {
        std::lock_guard<std::mutex> allocLock(pendingRawPageAllocMutex_);
        page = pendingRawPages_[pageIdx].load(std::memory_order_relaxed);
        if (!page) {
            page = new (std::nothrow) PendingRawSlot[kPendingPageSize]{};
            if (!page) return nullptr;
            pendingRawPages_[pageIdx].store(page, std::memory_order_release);
        }
    }
    return &page[index & kPendingPageMask];
}

ID3D12Resource* ScarlettDescriptorBridge::Heap::AcquireLiveStrideBuffer(ID3D12Device* device) const noexcept
{
    if (type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !visible_) return nullptr;
    if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) return liveStrideBuffer_.Get();
    if (!device) return nullptr;
    const std::lock_guard<std::mutex> lock(liveStrideMutex_);
    if (liveStrideMapped_.load(std::memory_order_acquire) != nullptr) return liveStrideBuffer_.Get();
    const UINT64 widthBytes = stride_layout::bytes;
    ComPtr<ID3D12Resource> buf;
    void* mapped = nullptr;
    if (!CreateMappedShaderTableBuffer(device, widthBytes, buf, mapped)) return nullptr;
    auto* dst = static_cast<uint32_t*>(mapped);
    std::memset(dst, 0, static_cast<size_t>(widthBytes));
    const size_t copyCount = (std::min)(static_cast<size_t>(DirectVisibleCount()), static_cast<size_t>(kLiveStrideTableDwords));
    dst[kLiveStrideTableDwords] = static_cast<uint32_t>(copyCount);
    const uint64_t genBefore = strideGeneration_.load(std::memory_order_seq_cst);
    for (size_t i = 0u; i < copyCount; ++i) {
        if (const uint32_t v = slotEncodedStrides_[i].load(std::memory_order_acquire); v != 0u) dst[i] = v;
    }
    liveStrideBuffer_ = std::move(buf);
    liveStrideMapped_.store(dst, std::memory_order_seq_cst);
    if (dynamicPool_) {
        std::lock_guard<std::mutex> poolStrideLock(dynamicPool_->strideMapMutex);
        dynamicPool_->liveStrideMapped.store(dst, std::memory_order_release);
    }
    if (strideGeneration_.load(std::memory_order_seq_cst) != genBefore) {
        for (size_t i = 0u; i < copyCount; ++i) dst[i] = slotEncodedStrides_[i].load(std::memory_order_acquire);
    }
    return liveStrideBuffer_.Get();
}

ID3D12Resource* ScarlettDescriptorBridge::Heap::AcquireLiveViewAddressBuffer(
    ID3D12Device* device, const ScarlettResourceAddressRegistry* resourceRegistry) const noexcept
{
    if (type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !visible_) return nullptr;
    if (liveViewAddressReady_.load(std::memory_order_acquire)) return liveViewAddressBuffer_.Get();
    if (!device) return nullptr;
    const std::lock_guard<std::mutex> lock(liveViewAddressMutex_);
    if (liveViewAddressReady_.load(std::memory_order_acquire)) return liveViewAddressBuffer_.Get();
    const UINT64 widthBytes = stride_layout::viewAddressBytes;
    ComPtr<ID3D12Resource> buf;
    void* mapped = nullptr;
    if (!CreateMappedShaderTableBuffer(device, widthBytes, buf, mapped)) return nullptr;
    auto* const dst = static_cast<uint64_t*>(mapped);
    std::memset(dst, 0, static_cast<size_t>(widthBytes));
    const UINT directCount = (std::min)(DirectVisibleCount(), kLiveViewAddressEntries);
    // Same clamped prefix value published in the t255 trailer.
    dst[kLiveViewAddressDirectCountEntry] = directCount;
    liveViewAddressBuffer_ = std::move(buf);
    // Publish mapped pointer before scanning stripes so concurrent commits write directly to dst.
    liveViewAddressMapped_.store(dst, std::memory_order_release);
    if (viewStripes_) {
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = viewStripes_[s];
            std::lock_guard<std::recursive_mutex> viewLock(stripe.mutex);
            for (const auto& kv : stripe.views) {
                if (kv.first < directCount && kv.second) {
                    dst[kv.first] = ScarlettDescriptorBridge::ComputeNativeViewTitleVa(*kv.second, resourceRegistry);
                }
            }
        }
    }
    liveViewAddressReady_.store(true, std::memory_order_release);
    return liveViewAddressBuffer_.Get();
}

bool ScarlettDescriptorBridge::Heap::HasAnyMetaBitInRange(UINT index, UINT count) const noexcept
{
    if (!metaBits_ || count == 0u || index >= initializedCount_) return false;
    const UINT end = index + (std::min)(count, initializedCount_ - index);
    UINT word = index >> 6u;
    const UINT lastWord = (end - 1u) >> 6u;
    if (lastWord >= metaWordCount_) return false;
    const uint64_t firstMask = ~0ull << (index & 63u);
    const UINT endBit = end & 63u;
    const uint64_t lastMask = (endBit != 0u) ? ((1ull << endBit) - 1ull) : ~0ull;
    if (word == lastWord) return (metaBits_[word].load(std::memory_order_acquire) & firstMask & lastMask) != 0ull;
    if ((metaBits_[word].load(std::memory_order_acquire) & firstMask) != 0ull) return true;
    for (++word; word < lastWord; ++word) {
        if (metaBits_[word].load(std::memory_order_acquire) != 0ull) return true;
    }
    return (metaBits_[lastWord].load(std::memory_order_acquire) & lastMask) != 0ull;
}

void ScarlettDescriptorBridge::Heap::ClearSlotViewMetadata(UINT index) noexcept
{
    if (!HasMetaBit(index)) return;
    std::unique_lock heapLock(heapMutex_);
    if (EraseUavShadowLocked(index)) SyncUavShadowCountLocked();
    const bool erasedLazyUav = lazyUavSlots_.erase(index) != 0u;
    const bool erasedLazySrv = lazySrvSlots_.erase(index) != 0u;
    if (erasedLazyUav || erasedLazySrv) {
        SyncLazySlotCountsLocked(false);
    }
    ClearMetaBit(index);
    InvalidateWriteMemo(index);
}

std::atomic<uint64_t>* ScarlettDescriptorBridge::Heap::EnsureLastSyncedTokenSigs() const noexcept
{
    if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) return existing;
    const UINT count = LogicalCount();
    if (count == 0u) return nullptr;
    std::lock_guard<std::mutex> lock(lastSyncedSigMutex_);
    if (auto* existing = lastSyncedTokenSigPtr_.load(std::memory_order_acquire)) return existing;
    std::unique_ptr<std::atomic<uint64_t>[]> alloc(new (std::nothrow) std::atomic<uint64_t>[count]{});
    if (!alloc) return nullptr;
    const UINT nzWords = (count + 63u) >> 6u;
    if (std::unique_ptr<std::atomic<uint64_t>[]> nzAlloc(new (std::nothrow) std::atomic<uint64_t>[nzWords]{}); nzAlloc) {
        auto* nzRaw = nzAlloc.get();
        lastSyncedTokenNonZeroBits_ = std::move(nzAlloc);
        lastSyncedTokenNonZeroWords_ = nzWords;
        lastSyncedTokenNonZeroBitsPtr_.store(nzRaw, std::memory_order_release);
    }
    std::unique_ptr<std::atomic<uint64_t>[]> cbv0(new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
    std::unique_ptr<std::atomic<uint64_t>[]> cbv1(new (std::nothrow) std::atomic<uint64_t>[nzWords]{});
    if (cbv0 && cbv1) {
        auto* raw0 = cbv0.get();
        auto* raw1 = cbv1.get();
        directCbvBoundBits_[0] = std::move(cbv0);
        directCbvBoundBits_[1] = std::move(cbv1);
        directCbvBoundWords_ = nzWords;
        directCbvBoundBitsPtr_[0].store(raw0, std::memory_order_release);
        directCbvBoundBitsPtr_[1].store(raw1, std::memory_order_release);
    }
    auto* raw = alloc.get();
    lastSyncedTokenSig_ = std::move(alloc);
    lastSyncedTokenSigCount_ = count;
    lastSyncedTokenSigPtr_.store(raw, std::memory_order_release);
    return raw;
}

void ScarlettDescriptorBridge::Heap::ClearDirectCbvSlotBoundRange(UINT startSlot, UINT count) const noexcept
{
    auto* bits0 = directCbvBoundBitsPtr_[0].load(std::memory_order_acquire);
    auto* bits1 = directCbvBoundBitsPtr_[1].load(std::memory_order_acquire);
    const UINT totalBits = directCbvBoundWords_ << 6u;
    if (count == 0u || !bits0 || !bits1 || directCbvBoundWords_ == 0u || startSlot >= totalBits) return;
    const UINT endSlot = startSlot + (std::min)(count, totalBits - startSlot);
    for (UINT cur = startSlot; cur < endSlot;) {
        const UINT w = cur >> 6u;
        const UINT bitStart = cur & 63u;
        const UINT run = (std::min)(64u - bitStart, endSlot - cur);
        const uint64_t mask = (run == 64u) ? ~0ull : (((uint64_t{1} << run) - 1ull) << bitStart);
        if ((bits0[w].load(std::memory_order_relaxed) & mask) != 0ull) bits0[w].fetch_and(~mask, std::memory_order_release);
        if ((bits1[w].load(std::memory_order_relaxed) & mask) != 0ull) bits1[w].fetch_and(~mask, std::memory_order_release);
        cur += run;
    }
}

void ScarlettDescriptorBridge::Heap::ClearDirectCbvBoundGeneration(uint32_t gen) const noexcept
{
    const uint32_t g = gen & 1u;
    if (directCbvGenHasBits_[g].load(std::memory_order_acquire) == 0u) return;
    if (auto* bits = directCbvBoundBitsPtr_[g].load(std::memory_order_acquire); bits && directCbvBoundWords_ > 0u) {
        for (UINT w = 0u; w < directCbvBoundWords_; ++w) {
            if (bits[w].load(std::memory_order_relaxed) != 0ull) bits[w].store(0ull, std::memory_order_release);
        }
    }
    directCbvGenHasBits_[g].store(0u, std::memory_order_release);
}

void ScarlettDescriptorBridge::Heap::StoreLastSyncedTokenSig(UINT slot, uint64_t sig,
    bool markCbvBound, bool invalidateMirrorRo) const noexcept
{
    auto* sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs || slot >= lastSyncedTokenSigCount_) return;
    if (markCbvBound) MarkDirectCbvSlotBound(slot);
    else ClearDirectCbvSlotBound(slot);
    StoreLastSyncedTokenSigNoClear(slot, sig, invalidateMirrorRo);
}

void ScarlettDescriptorBridge::Heap::StoreLastSyncedTokenSigNoClear(UINT slot, uint64_t sig,
    bool invalidateMirrorRo) const noexcept
{
    auto* sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    if (!sigs || slot >= lastSyncedTokenSigCount_) return;
    auto* const nz = lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
    const UINT w = slot >> 6u;
    const uint64_t bit = uint64_t{1} << (slot & 63u);
    sigs[slot].store(sig, std::memory_order_seq_cst);
    if (sig == 0ull && invalidateMirrorRo) {
        if (auto* const rh = rollingPageHashesPtr_.load(std::memory_order_acquire)) {
            const UINT pageIdx = slot >> 7u;
            if (pageIdx < rollingPageHashCount_) {
                rh[size_t{pageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                rh[size_t{pageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
            }
        }
        if (!cpuRanges_.empty()) {
            if (auto* const roDirty = mirrorRoForceDirtyBitsPtr_.load(std::memory_order_acquire)) {
                const uint64_t slotAddr = cpuRanges_[0].At(slot);
                if (slotAddr >= mirrorRoBasePage_) {
                    const UINT blkIdx = static_cast<UINT>((slotAddr - mirrorRoBasePage_) >> 16u);
                    const UINT blkWord = blkIdx >> 6u;
                    if (blkWord < mirrorRoForceDirtyWords_) {
                        roDirty[blkWord].fetch_or(uint64_t{1} << (blkIdx & 63u), std::memory_order_release);
                        mirrorRoSigClearEpoch_.fetch_add(1ull, std::memory_order_release);
                    }
                }
            }
        }
    }
    if (!nz || w >= lastSyncedTokenNonZeroWords_) return;
    if (sig != 0ull) {
        if ((nz[w].load(std::memory_order_seq_cst) & bit) == 0ull) nz[w].fetch_or(bit, std::memory_order_release);
    } else if ((nz[w].load(std::memory_order_acquire) & bit) != 0ull) {
        nz[w].fetch_and(~bit, std::memory_order_seq_cst);
        if (sigs[slot].load(std::memory_order_seq_cst) != 0ull) nz[w].fetch_or(bit, std::memory_order_release);
    }
}

void ScarlettDescriptorBridge::Heap::FinalizeLastSyncedTokenNonZeroRange(UINT startSlot, UINT count) const noexcept
{
    auto* const sigs = lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
    auto* const nz = lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
    if (count == 0u || !sigs || !nz || startSlot >= lastSyncedTokenSigCount_ || lastSyncedTokenNonZeroWords_ == 0u) return;
    const UINT clampedCount = (std::min)(count, lastSyncedTokenSigCount_ - startSlot);
    if (clampedCount == 0u) return;
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const UINT endSlot = startSlot + clampedCount;
    const UINT lastWord = (std::min)((endSlot - 1u) >> 6u, lastSyncedTokenNonZeroWords_ - 1u);
    for (UINT w = startSlot >> 6u; w <= lastWord; ++w) {
        const UINT wordBase = w << 6u;
        const UINT sEnd = (std::min)(endSlot, wordBase + 64u);
        uint64_t setMask = 0ull, clearMask = 0ull;
        for (UINT s = (std::max)(startSlot, wordBase); s < sEnd; ++s) {
            (sigs[s].load(std::memory_order_relaxed) != 0ull ? setMask : clearMask) |= (uint64_t{1} << (s & 63u));
        }
        if (setMask && (nz[w].load(std::memory_order_seq_cst) & setMask) != setMask) {
            nz[w].fetch_or(setMask, std::memory_order_release);
        }
        if (clearMask && (nz[w].load(std::memory_order_acquire) & clearMask) != 0ull) {
            nz[w].fetch_and(~clearMask, std::memory_order_seq_cst);
            uint64_t reSetMask = 0ull, cm = clearMask;
            while (cm != 0ull) {
                const UINT bitIdx = static_cast<UINT>(std::countr_zero(cm));
                cm &= cm - 1ull;
                const UINT s = wordBase + bitIdx;
                if (s < lastSyncedTokenSigCount_ && sigs[s].load(std::memory_order_seq_cst) != 0ull) {
                    reSetMask |= (uint64_t{1} << bitIdx);
                }
            }
            if (reSetMask) nz[w].fetch_or(reSetMask, std::memory_order_release);
        }
    }
}

// --- Shadow, UAV sync, bridge destruction, and layout helpers ---

UINT ScarlettDescriptorBridge::EncodeBufferStride(DXGI_FORMAT format, UINT structuredStride, bool raw) noexcept
{
    const srv_backing::IntegerFormatKind kind = srv_backing::ClassifyIntegerUmaSrvFormat(format);
    if (structuredStride != 0u) return srv_backing::EncodeBufferStride(kind, structuredStride);
    if (raw) return 1u; // Raw ByteAddressBuffer views carry byte stride 1 with kind 0.
    return srv_backing::EncodeBufferStride(kind, srv_backing::TypedBufferElementBytes(format));
}

bool ScarlettDescriptorBridge::AcquireUnalignedRawBufferShadow(ID3D12Resource* srcRes,
    UINT64 startBytes, UINT64 spanBytes, bool allowUav, ComPtr<ID3D12Resource>& outShadow) const noexcept
{
    return GetOrCreateUnalignedRawBufferShadow(srcRes, startBytes, spanBytes, allowUav, outShadow);
}

HRESULT ScarlettDescriptorBridge::WriteShadowedUnorderedAccessView(D3D12_CPU_DESCRIPTOR_HANDLE dest,
    UavShadowEntry shadowEntry, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, UINT encodedStrideOverride)
{
    return WriteUavWithShadow(dest, std::move(shadowEntry), counter, desc, encodedStrideOverride);
}

void ScarlettDescriptorBridge::FlushBatchedEvictionEpochs(
    ScarlettDescriptorBridge* self,
    bool bumpRecordEvict, bool bumpDirectMirror, bool bumpPendingRaw) noexcept
{
    if (!self) return;
    if (bumpRecordEvict) self->cpuMirrorRecordEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
    if (bumpDirectMirror) self->directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    if (bumpPendingRaw) self->BumpPendingRawInvalidationEpoch();
}

void ScarlettDescriptorBridge::ForgetRetiredBufferProjection(UINT64 token) noexcept
{
    if (!token) return;
    // The backing and its shadows may still serve another title registration.
    // Retire only records minted for this token, including copied CPU tokens.
    auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
    const bool removedMirror = store && store->ForgetResource(nullptr, false, nullptr, token);
    const bool removedNative = PurgeNativeViewResource(nullptr, false, true, token);
    // Cached raw resolutions validate their mirror record generation. The
    // registry has already invalidated pending VA ranges for this token.
    if (removedMirror) cpuMirrorRecordEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
    if (removedMirror || removedNative) directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
}

void ScarlettDescriptorBridge::ForgetMirroredResource(
    ID3D12Resource* resource, bool allowComDeref, bool enqueueRebind) noexcept
{
    if (!resource) return;
    auto& batch = CurrentThreadEvictionEpochBatch();
    const bool batched = (batch.depth > 0u);
    if (batched && batch.bridge && batch.bridge != this) {
        batch.Flush();
    }
    if (batched) {
        batch.bridge = this;
        batch.flushFn = &ScarlettDescriptorBridge::FlushBatchedEvictionEpochs;
    }
    const bool isBufferResource =
        allowComDeref && (resource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (!enqueueRebind && !isBufferResource && (!batched || !batch.deferredTexEvictBumped)) {
        deferredTexEvictEpoch_.fetch_add(1ull, std::memory_order_acq_rel);
        if (batched) batch.deferredTexEvictBumped = true;
    }
    ID3D12Resource* const unwrapped = allowComDeref ? ScarlettResource::UnwrapIfMaterialized(resource) : nullptr;
    memory::ResourceAliasManager::Instance().EraseShadowTwinsForSource(resource);
    if (unwrapped && unwrapped != resource) {
        memory::ResourceAliasManager::Instance().EraseShadowTwinsForSource(unwrapped);
    }
    bool removedMirror = false, removedPendingRawMirror = false;
    if (CpuMirrorRecordStore* store = cpuMirrorStorePtr_.load(std::memory_order_acquire)) {
        removedMirror = store->ForgetResource(resource, allowComDeref, &removedPendingRawMirror);
        if (removedMirror) {
            if (batched) batch.dirtyRecordEvict = true;
            else cpuMirrorRecordEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
        }
    }
    const bool removedNative = PurgeNativeViewResource(resource, allowComDeref, enqueueRebind);
    // Forget unaligned shadows AFTER releasing mirror/native-view ComPtrs so
    // IsComExclusivelyOwned succeeds and freed shadows recycle immediately.
    const bool removedShadow = unalignedRawShadows_.ForgetResource(resource, unwrapped);
    if (!(removedShadow || removedMirror || removedNative)) return;
    // In CPU-copy mirror mode every PendingRaw cache lookup validates the cached
    // MirrorViewRecord generation via IsCpuMirrorTokenLive / IsRecordLiveWithKind,
    // ForgetResource already bumped per-slot generations for all records referencing
    // this resource (including uavShadow.sourceNativeResource), and PurgeOverflowResource
    // purged all cached overflow entries referencing it. Do not wipe all unrelated
    // PendingRawHistoryStore / DeferredUmaTex epochs on routine buffer/shadow evictions.
    const bool mirrorEnabled = cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
    if (removedShadow && !removedMirror) {
        if (batched) batch.dirtyRecordEvict = true;
        else cpuMirrorRecordEvictionEpoch_.fetch_add(1ull, std::memory_order_release);
    }
    const bool needPendingRaw = !mirrorEnabled &&
        (removedShadow || removedNative || removedPendingRawMirror);
    if (batched) {
        batch.dirtyDirectMirror = true;
        if (needPendingRaw) batch.dirtyPendingRaw = true;
    } else {
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
        if (needPendingRaw) BumpPendingRawInvalidationEpoch();
    }
}

bool ScarlettDescriptorBridge::RecordUavShadowPreSync(
    ID3D12GraphicsCommandList* list, const UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceCurrentState, D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive, bool* outClobberedComputeAndHeaps,
    std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates,
    bool* pipelineStatisticsConflict) const noexcept
{
    return RecordUavShadowSyncImpl(list, entry, true, sourceCurrentState, shadowCurrentState,
                                   outKeepAlive, outClobberedComputeAndHeaps, sourceSubresourceStates,
                                   false, pipelineStatisticsConflict);
}

bool ScarlettDescriptorBridge::RecordUavShadowPostSync(
    ID3D12GraphicsCommandList* list, const UavShadowEntry& entry,
    D3D12_RESOURCE_STATES sourceCurrentState, D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive, bool* outClobberedGraphicsAndHeaps,
    std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates, bool avoidDepthDraw,
    bool* pipelineStatisticsConflict,
    std::span<const WritableBufferRange> clearBufferRanges) const noexcept
{
    return RecordUavShadowSyncImpl(list, entry, false, sourceCurrentState, shadowCurrentState,
                                   outKeepAlive, outClobberedGraphicsAndHeaps, sourceSubresourceStates,
                                   avoidDepthDraw, pipelineStatisticsConflict, clearBufferRanges);
}

UINT ScarlettDescriptorBridge::RecordUavShadowPreSync(
    ID3D12GraphicsCommandList* list, const DynamicTableLease* lease,
    D3D12_RESOURCE_STATES sourceCurrentState, D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive) const noexcept
{
    if (!list || !lease || lease->uavShadows_.empty()) return 0u;
    UINT synced = 0u;
    for (const UavShadowEntry& entry : lease->uavShadows_) {
        if (RecordUavShadowSyncImpl(list, entry, true, sourceCurrentState, shadowCurrentState, outKeepAlive)) ++synced;
    }
    return synced;
}

UINT ScarlettDescriptorBridge::RecordUavShadowPostSync(
    ID3D12GraphicsCommandList* list, const DynamicTableLease* lease,
    D3D12_RESOURCE_STATES sourceCurrentState, D3D12_RESOURCE_STATES shadowCurrentState,
    std::vector<ComPtr<ID3D12Resource>>* outKeepAlive, bool* outClobberedGraphicsAndHeaps) const noexcept
{
    if (!list || !lease || lease->uavShadows_.empty()) return 0u;
    UINT synced = 0u;
    for (const UavShadowEntry& entry : lease->uavShadows_) {
        if (RecordUavShadowSyncImpl(list, entry, false, sourceCurrentState, shadowCurrentState,
                                    outKeepAlive, outClobberedGraphicsAndHeaps)) ++synced;
    }
    return synced;
}

UINT ScarlettDescriptorBridge::CollectUavShadowsForGpuRange(
    D3D12_GPU_DESCRIPTOR_HANDLE tableGpu, UINT count,
    std::vector<UavShadowEntry>& outEntries) const noexcept
{
    outEntries.clear();
    if (tableGpu.ptr == 0ull || count == 0u || totalUavShadowCount_.load(std::memory_order_acquire) <= 0) return 0u;
    BridgeSharedLockGuard lock(*this);
    for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (!heap || heap->uavShadowCount_.load(std::memory_order_acquire) == 0u) continue;
        UINT index = 0u;
        bool matched = false;
        for (const Range& range : heap->gpuRanges_) {
            if (range.Index(tableGpu.ptr, 1u, index)) { matched = true; break; }
        }
        if (!matched || index >= heap->LogicalCount()) continue;
        const UINT clamped = (std::min)(count, heap->LogicalCount() - index);
        if (!heap->HasAnyMetaBitInRange(index, clamped)) return 0u;
        std::shared_lock heapLock(heap->heapMutex_);
        const UINT last = (std::min)(index + clamped, heap->initializedCount_) - 1u;
        try {
            for (UINT word = index >> 6u; word <= (last >> 6u); ++word) {
                uint64_t bits = heap->metaBits_[word].load(std::memory_order_acquire);
                while (bits) {
                    const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(bits));
                    bits &= bits - 1u;
                    if (slot < index || slot > last) continue;
                    const auto found = heap->uavShadowSlots_.find(slot);
                    if (found != heap->uavShadowSlots_.end() && found->second.shadowResource) {
                        outEntries.push_back(found->second);
                    }
                    if (!heap->rawTwinShadowSlots_.empty()) {
                        const auto rawFound = heap->rawTwinShadowSlots_.find(slot);
                        if (rawFound != heap->rawTwinShadowSlots_.end() && rawFound->second.shadowResource) {
                            outEntries.push_back(rawFound->second);
                        }
                    }
                }
            }
        } catch (const std::bad_alloc&) {}
        return static_cast<UINT>(outEntries.size());
    }
    return 0u;
}

HRESULT ScarlettDescriptorBridge::CollectDirectBindlessReadOnlyBufferShadows(
    ID3D12DescriptorHeap* visibleHeap,
    std::vector<UavShadowEntry>& outEntries) const noexcept
try
{
    outEntries.clear();
    if (!visibleHeap || totalUavShadowCount_.load(std::memory_order_acquire) <= 0) {
        return S_OK;
    }
    BridgeSharedLockGuard lock(*this);
    for (const Heap* heap : heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]) {
        if (!heap || heap->visible_.Get() != visibleHeap) continue;
        if (heap->uavShadowCount_.load(std::memory_order_acquire) == 0u) {
            break;
        }
        const UINT directLimit = heap->DirectVisibleCount();
        std::shared_lock heapLock(heap->heapMutex_);
        const auto collectMap = [&](const std::unordered_map<UINT, UavShadowEntry>& shadowMap) {
            for (const auto& [slot, shadow] : shadowMap) {
                if (slot < directLimit && shadow.shadowResource && shadow.readOnly &&
                    (shadow.copyByteSize > 0ull ||
                     (shadow.sourceFormat == DXGI_FORMAT_UNKNOWN &&
                      shadow.shadowFormat == DXGI_FORMAT_UNKNOWN))) {
                    outEntries.push_back(shadow);
                }
            }
        };
        collectMap(heap->uavShadowSlots_);
        collectMap(heap->rawTwinShadowSlots_);
        break;
    }
    return S_OK;
}
catch (const std::bad_alloc&) {
    outEntries.clear();
    return E_OUTOFMEMORY;
}
catch (...) {
    outEntries.clear();
    return E_FAIL;
}

ScarlettDescriptorBridge::ScarlettDescriptorBridge(
    ID3D12Device* device, std::shared_ptr<const ScarlettResourceAddressRegistry> resourceRegistry)
    : device_(device),
      resourceRegistry_(std::move(resourceRegistry))
{
    pendingRawVaPointMemo_.reset(
        new (std::nothrow) std::atomic<uint64_t>[kPendingRawVaPointMemoSlots]{});
    InitializeFrameTableRetention();
    try {
        shadowTwinLifeGuard_ = std::make_shared<int>(0);
    } catch (...) {
    }
}

ScarlettDescriptorBridge::~ScarlettDescriptorBridge() noexcept
{
    retainedFrameTables_.reset();
    UnregisterVisibleViewHeapsForBridge(this);
    descriptor_bridge_detail::NoteHeapChanged();
    if (neutralTexUpload_ &&
        (pool_core::IsProcessShuttingDown() ||
         !neutralTexUpload_->CanRetire(device_.Get(), descriptor_bridge_detail::NeutralTextureUpload::kWaitMs))) {
        // A live device with no completion proof can still reference this batch.
        // Keep these native dependencies alive through process exit.
        static_cast<void>(neutralTexUpload_.release());
    }
}

void ScarlettDescriptorBridge::SetTranslatedHeapLayout(UINT viewHeapLimit, UINT rawViewsBase) noexcept
{
    if (rawViewsBase != 0u) {
        const UINT effectiveLimit = (viewHeapLimit != 0u) ? viewHeapLimit : (rawViewsBase - 1u);
        if (rawViewsBase > (1u << 30u) || rawViewsBase <= effectiveLimit ||
            UINT64{rawViewsBase} + UINT64{effectiveLimit} + 1ull > UINT64{UINT_MAX}) return;
        translatedViewHeapLimit_.store(effectiveLimit, std::memory_order_release);
        translatedRawViewsBase_.store(rawViewsBase, std::memory_order_release);
    } else {
        translatedViewHeapLimit_.store(viewHeapLimit, std::memory_order_release);
        translatedRawViewsBase_.store(0u, std::memory_order_release);
    }
}

// --- Clear-view, RTV/DSV, and handle materialization ---

template<auto Method, class Desc>
HRESULT ScarlettDescriptorBridge::WriteClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                       ClearMetadata metadata, ID3D12Resource* resource, const Desc* desc)
{
    std::shared_lock lock(mutex_);
    const Span slot = FindCpu(type, dest.ptr, 1);
    if (!slot.heap) return E_INVALIDARG;
    if (!CanMirror(slot)) return E_ACCESSDENIED;
    std::unique_lock heapLock(slot.heap->heapMutex_);
    if (slot.heap->HasMetaBit(slot.index)) {
        if (slot.heap->EraseUavShadowLocked(slot.index)) slot.heap->SyncUavShadowCountLocked();
        slot.heap->ClearMetaBit(slot.index);
    }
    (device_.Get()->*Method)(resource, desc, slot.heap->CpuAt(slot.index));
    ClearMetadata previous = std::move(slot.heap->clearViews_[slot.index]);
    slot.heap->clearViews_[slot.index] = std::move(metadata);
    if (!Publish(slot)) {
        slot.heap->clearViews_[slot.index] = std::move(previous);
        return E_ACCESSDENIED;
    }
    if (slot.heap->clearViews_[slot.index].resource != nullptr) {
        slot.heap->clearViewCount_.store(1u, std::memory_order_release);
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::RecordLazyRenderTargetView(ScarlettResource* sr, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
    if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_RENDER_TARGET_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
    const D3D12_RENDER_TARGET_VIEW_DESC* effDesc = ReconcileDesktopRtvDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);
    ClearMetadata metadata{};
    metadata.lazyHandle = sr->GetLazyHandle();
    if (!metadata.lazyHandle) return E_OUTOFMEMORY;
    metadata.hasLazyDesc = hasRawDesc;
    if (hasRawDesc) metadata.lazyRtvDesc = rawCopy;
    metadata.lazyMaterialized = false;
    metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
    metadata.logicalFormat = (hasRawDesc && rawCopy.Format != DXGI_FORMAT_UNKNOWN)
        ? rawCopy.Format
        : (sr->ScarlettDesc().Format != DXGI_FORMAT_UNKNOWN
               ? sr->ScarlettDesc().Format : metadata.format);
    if (effDesc) PopulateRtvClearSlice(metadata, *effDesc);
    else metadata.arraySize = UINT_MAX;
    const D3D12_RENDER_TARGET_VIEW_DESC nullRtv = MakeNullRtvDesc(effDesc);
    return WriteClearView<&ID3D12Device::CreateRenderTargetView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest, std::move(metadata), nullptr, &nullRtv);
}

HRESULT ScarlettDescriptorBridge::RecordLazyDepthStencilView(ScarlettResource* sr, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!sr) return E_INVALIDARG;
    const D3D12_RESOURCE_DESC& plannedDesc = sr->PlannedNativeDesc();
    if (!(plannedDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC rawCopy{};
    const bool hasRawDesc = desc && view_reconcile_detail::ReadDescSafe(desc, rawCopy);
    if (desc && !hasRawDesc) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return E_INVALIDARG;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* effDesc = ReconcileDesktopDsvDesc(
        *device_.Get(), sr, hasRawDesc ? &rawCopy : nullptr, reconciled);
    ClearMetadata metadata{};
    metadata.lazyHandle = sr->GetLazyHandle();
    if (!metadata.lazyHandle) return E_OUTOFMEMORY;
    metadata.hasLazyDesc = hasRawDesc;
    if (hasRawDesc) metadata.lazyDsvDesc = rawCopy;
    metadata.lazyMaterialized = false;
    metadata.format = (effDesc && effDesc->Format != DXGI_FORMAT_UNKNOWN) ? effDesc->Format : plannedDesc.Format;
    metadata.logicalFormat = (hasRawDesc && rawCopy.Format != DXGI_FORMAT_UNKNOWN)
        ? rawCopy.Format
        : (sr->ScarlettDesc().Format != DXGI_FORMAT_UNKNOWN
               ? sr->ScarlettDesc().Format : metadata.format);
    if (effDesc) PopulateDsvClearSlice(metadata, *effDesc);
    else metadata.arraySize = UINT_MAX;
    const D3D12_DEPTH_STENCIL_VIEW_DESC nullDsv = MakeNullDsvDesc(effDesc);
    return WriteClearView<&ID3D12Device::CreateDepthStencilView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest, std::move(metadata), nullptr, &nullDsv);
}

HRESULT ScarlettDescriptorBridge::CreateRenderTargetView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        return RecordLazyRenderTargetView(sr, desc, dest);
    }
    auto* original = resource;
    resource = ScarlettResource::Unwrap(resource);
    if (!resource && !desc) return E_INVALIDARG;
    if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const DXGI_FORMAT logicalFormat = (desc && desc->Format != DXGI_FORMAT_UNKNOWN)
        ? desc->Format : QueryScarlettOriginalResourceFormat(original);
    D3D12_RENDER_TARGET_VIEW_DESC reconciled{};
    ScarlettViewReconcileResult reconcile{};
    desc = ReconcileDesktopRtvDesc(*device_.Get(), original, desc, reconciled, DXGI_FORMAT_UNKNOWN, &reconcile);
    if (!resource && !desc) return E_INVALIDARG;
    ClearMetadata metadata = BuildRtvClearMetadata(resource, desc);
    // A caller-created null texture RTV has a desktop format but no backing.
    // Do not infer a format for failed unwraps, expired lazy views, or
    // unsupported formats. The attachment binder uses this exact format.
    if (!original && desc && !reconcile.unsupportedOnDevice &&
        desc->Format != DXGI_FORMAT_UNKNOWN && !IsTypelessDxgiFormat(desc->Format) &&
        desc->ViewDimension >= D3D12_RTV_DIMENSION_TEXTURE1D &&
        desc->ViewDimension <= D3D12_RTV_DIMENSION_TEXTURE3D) {
        metadata.format = desc->Format;
        PopulateRtvClearSlice(metadata, *desc);
    }
    if (logicalFormat != DXGI_FORMAT_UNKNOWN) metadata.logicalFormat = logicalFormat;
    return WriteClearView<&ID3D12Device::CreateRenderTargetView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV, dest, std::move(metadata), resource, desc);
}

HRESULT ScarlettDescriptorBridge::CreateDepthStencilView(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (auto* sr = ScarlettResource::TryFromResource(resource); sr && !sr->IsMaterialized()) {
        return RecordLazyDepthStencilView(sr, desc, dest);
    }
    auto* original = resource;
    resource = ScarlettResource::Unwrap(resource);
    if (!resource && !desc) return E_INVALIDARG;
    if (resource && !(resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest.ptr, 1);
        return DXGI_ERROR_UNSUPPORTED;
    }
    const DXGI_FORMAT logicalFormat = (desc && desc->Format != DXGI_FORMAT_UNKNOWN)
        ? desc->Format : QueryScarlettOriginalResourceFormat(original);
    D3D12_DEPTH_STENCIL_VIEW_DESC reconciled{};
    desc = ReconcileDesktopDsvDesc(*device_.Get(), original, desc, reconciled);
    if (!resource && !desc) return E_INVALIDARG;
    ClearMetadata metadata = BuildDsvClearMetadata(resource, desc);
    if (logicalFormat != DXGI_FORMAT_UNKNOWN) metadata.logicalFormat = logicalFormat;
    return WriteClearView<&ID3D12Device::CreateDepthStencilView>(
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV, dest, std::move(metadata), resource, desc);
}

HRESULT ScarlettDescriptorBridge::MaterializeHandle(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T scarlettHandle,
                          D3D12_CPU_DESCRIPTOR_HANDLE* outNativeHandle)
{
    if (outNativeHandle) *outNativeHandle = {};
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, scarlettHandle, view, nullptr);
        if (SUCCEEDED(hr) && outNativeHandle) *outNativeHandle = view.handle;
        return hr;
    }
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        LazyUavSlot lazyUavSlot{};
        LazySrvSlot lazySrvSlot{};
        bool hasLazyUav = false, hasLazySrv = false;
        D3D12_CPU_DESCRIPTOR_HANDLE nativeHandle{};
        {
            std::shared_lock lock(mutex_);
            const Span slot = FindCpu(type, scarlettHandle, 1);
            if (!slot.heap || !Initialized(*slot.heap, slot.index, 1)) return E_INVALIDARG;
            MaterializeRange(*slot.heap, slot.index, 1u);
            nativeHandle = slot.heap->CpuAt(slot.index);
            if (slot.heap->HasMetaBit(slot.index)) {
                const bool checkUav = slot.heap->lazyUavCount_.load(std::memory_order_acquire) != 0u;
                const bool checkSrv = slot.heap->lazySrvCount_.load(std::memory_order_acquire) != 0u;
                if (checkUav || checkSrv) {
                    std::shared_lock heapLock(slot.heap->heapMutex_);
                    if (checkUav) {
                        if (auto it = slot.heap->lazyUavSlots_.find(slot.index); it != slot.heap->lazyUavSlots_.end()) {
                            lazyUavSlot = it->second;
                            hasLazyUav = true;
                        }
                    }
                    if (!hasLazyUav && checkSrv) {
                        if (auto it = slot.heap->lazySrvSlots_.find(slot.index); it != slot.heap->lazySrvSlots_.end()) {
                            lazySrvSlot = it->second;
                            hasLazySrv = true;
                        }
                    }
                }
            }
        }
        if (!hasLazyUav && !hasLazySrv) {
            if (outNativeHandle) *outNativeHandle = nativeHandle;
            return S_OK;
        }
        auto acquireNative = [](const std::shared_ptr<ScarlettResourceLazyHandle>& h,
                                ComPtr<ScarlettResource>& outSr) noexcept -> HRESULT {
            if (!h) return DXGI_ERROR_UNSUPPORTED;
            outSr = h->AcquireStrong();
            if (!outSr) return DXGI_ERROR_UNSUPPORTED;
            return outSr->EnsureNative() ? S_OK : E_OUTOFMEMORY;
        };
        ComPtr<ScarlettResource> sr;
        if (hasLazySrv) {
            if (const HRESULT hr = acquireNative(lazySrvSlot.resourceHandle, sr); FAILED(hr)) return hr;
            const HRESULT hr = CreateShaderResourceView(
                sr.Get(), lazySrvSlot.hasRawDesc ? &lazySrvSlot.rawDesc : nullptr, {scarlettHandle});
            if (SUCCEEDED(hr) && outNativeHandle) *outNativeHandle = nativeHandle;
            return hr;
        }
        if (const HRESULT hr = acquireNative(lazyUavSlot.resourceHandle, sr); FAILED(hr)) return hr;
        ComPtr<ScarlettResource> counterSr;
        ID3D12Resource* counterRes = lazyUavSlot.eagerCounter.Get();
        if (lazyUavSlot.counterHandle) {
            if (const HRESULT hr = acquireNative(lazyUavSlot.counterHandle, counterSr); FAILED(hr)) return hr;
            counterRes = counterSr.Get();
        }
        const HRESULT hr = CreateUnorderedAccessView(
            sr.Get(), counterRes, lazyUavSlot.hasRawDesc ? &lazyUavSlot.rawDesc : nullptr, {scarlettHandle});
        if (SUCCEEDED(hr) && outNativeHandle) *outNativeHandle = nativeHandle;
        return hr;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE resolved{};
    const HRESULT hr = ResolveCpu(type, scarlettHandle, 1, resolved, true);
    if (SUCCEEDED(hr) && outNativeHandle) *outNativeHandle = resolved;
    return hr;
}

bool ScarlettDescriptorBridge::TryGetCachedClearMetadata(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                               CachedClearMetadata& out) const noexcept
{
    out = {};
    std::shared_lock lock(mutex_);
    const Span slot = FindCpu(type, destination, 1);
    if (!slot.heap || slot.heap->clearViews_.empty() || !Initialized(*slot.heap, slot.index, 1)) return false;
    std::shared_lock heapLock(slot.heap->heapMutex_);
    const auto& entry = slot.heap->clearViews_[slot.index];
    out.resource = entry.resource.Get();
    out.stagingHeap = slot.heap->staging_.Get();
    out.nativeHandle = slot.heap->CpuAt(slot.index);
    out.format = entry.format;
    out.logicalFormat = entry.logicalFormat != DXGI_FORMAT_UNKNOWN
        ? entry.logicalFormat : entry.format;
    out.mipSlice = entry.mip;
    out.planeSlice = entry.plane;
    out.dsvFlags = entry.depthFlags;
    out.clearRestoreCommon = (entry.clearRestoreCommon == ClearMetadata::kClearRestoreTrue);
    out.lazyMaterialized = entry.lazyMaterialized;
    return true;
}

size_t ScarlettDescriptorBridge::PurgeClearViewResource(ID3D12Resource* nativeResource) noexcept
{
    if (!nativeResource) return 0u;
    std::vector<ComPtr<ID3D12Resource>> toRelease;
    size_t purged = 0u;
    {
        // Shared bridge lock (never exclusive): heapsByType_ is immutable while shared-locked,
        // and each RTV/DSV heap's heapMutex_ protects its clearViews_ entries.
        BridgeSharedLockGuard lock(*this);
        constexpr D3D12_DESCRIPTOR_HEAP_TYPE kClearTypes[2] = {
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
        };
        for (const D3D12_DESCRIPTOR_HEAP_TYPE clearType : kClearTypes) {
            for (Heap* heap : heapsByType_[static_cast<size_t>(clearType)]) {
                if (!heap || heap->clearViews_.empty() ||
                    heap->clearViewCount_.load(std::memory_order_acquire) == 0u) {
                    continue;
                }
                bool hasMatch = false;
                {
                    std::shared_lock heapReadLock(heap->heapMutex_);
                    for (const auto& entry : heap->clearViews_) {
                        if (entry.resource.Get() == nativeResource) {
                            hasMatch = true;
                            break;
                        }
                    }
                }
                if (!hasMatch) continue;
                std::unique_lock heapLock(heap->heapMutex_);
                bool anyRemaining = false;
                for (auto& entry : heap->clearViews_) {
                    if (entry.resource.Get() == nativeResource) {
                        try { toRelease.push_back(std::move(entry.resource)); }
                        catch (...) { entry.resource.Reset(); }
                        entry = ClearMetadata{};
                        ++purged;
                    } else if (entry.resource != nullptr) {
                        anyRemaining = true;
                    }
                }
                if (!anyRemaining) {
                    heap->clearViewCount_.store(0u, std::memory_order_release);
                }
            }
        }
    }
    return purged;
}

void ScarlettDescriptorBridge::PopulateRtvClearSlice(ClearMetadata& metadata, const D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
{
    switch (desc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:      metadata.mip = desc.Texture1D.MipSlice; break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        metadata.mip = desc.Texture1DArray.MipSlice;
        metadata.firstArraySlice = desc.Texture1DArray.FirstArraySlice;
        metadata.arraySize = desc.Texture1DArray.ArraySize;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:      metadata.mip = desc.Texture2D.MipSlice; metadata.plane = desc.Texture2D.PlaneSlice; break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        metadata.mip = desc.Texture2DArray.MipSlice;
        metadata.plane = desc.Texture2DArray.PlaneSlice;
        metadata.firstArraySlice = desc.Texture2DArray.FirstArraySlice;
        metadata.arraySize = desc.Texture2DArray.ArraySize;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        metadata.firstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
        metadata.arraySize = desc.Texture2DMSArray.ArraySize;
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D:      metadata.mip = desc.Texture3D.MipSlice; break;
    default: break;
    }
}

void ScarlettDescriptorBridge::PopulateDsvClearSlice(ClearMetadata& metadata, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
{
    switch (desc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:      metadata.mip = desc.Texture1D.MipSlice; break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        metadata.mip = desc.Texture1DArray.MipSlice;
        metadata.firstArraySlice = desc.Texture1DArray.FirstArraySlice;
        metadata.arraySize = desc.Texture1DArray.ArraySize;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:      metadata.mip = desc.Texture2D.MipSlice; break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        metadata.mip = desc.Texture2DArray.MipSlice;
        metadata.firstArraySlice = desc.Texture2DArray.FirstArraySlice;
        metadata.arraySize = desc.Texture2DArray.ArraySize;
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        metadata.firstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
        metadata.arraySize = desc.Texture2DMSArray.ArraySize;
        break;
    default: break;
    }
    metadata.depthFlags = desc.Flags;
}

uint8_t ScarlettDescriptorBridge::ProbeClearRestoreCommon(ID3D12Resource* resource) noexcept
{
    UINT tag = 0u, bytes = sizeof(tag);
    return (resource && SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommonGuid, &bytes, &tag)) &&
            bytes == sizeof(tag) && tag == 1u)
        ? ClearMetadata::kClearRestoreTrue : ClearMetadata::kClearRestoreFalse;
}

auto ScarlettDescriptorBridge::BuildRtvClearMetadata(ID3D12Resource* resource,
                                           const D3D12_RENDER_TARGET_VIEW_DESC* desc) noexcept -> ClearMetadata
{
    ClearMetadata metadata{};
    if (resource && (!desc || (desc->ViewDimension >= D3D12_RTV_DIMENSION_TEXTURE1D &&
                               desc->ViewDimension <= D3D12_RTV_DIMENSION_TEXTURE3D))) {
        metadata.resource = resource;
        metadata.format = (desc && desc->Format != DXGI_FORMAT_UNKNOWN) ? desc->Format : resource->GetDesc().Format;
        // No distinct logical record reaches this helper; callers that hold
        // the original title record overwrite logicalFormat after building.
        metadata.logicalFormat = metadata.format;
        if (desc) PopulateRtvClearSlice(metadata, *desc);
        else metadata.arraySize = UINT_MAX;
        metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
    }
    return metadata;
}

auto ScarlettDescriptorBridge::BuildDsvClearMetadata(ID3D12Resource* resource,
                                           const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) noexcept -> ClearMetadata
{
    ClearMetadata metadata{};
    if (resource && (!desc || (desc->ViewDimension >= D3D12_DSV_DIMENSION_TEXTURE1D &&
                               desc->ViewDimension <= D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY))) {
        metadata.resource = resource;
        metadata.format = (desc && desc->Format != DXGI_FORMAT_UNKNOWN) ? desc->Format : resource->GetDesc().Format;
        // No distinct logical record reaches this helper; callers that hold
        // the original title record overwrite logicalFormat after building.
        metadata.logicalFormat = metadata.format;
        if (desc) PopulateDsvClearSlice(metadata, *desc);
        else metadata.arraySize = UINT_MAX;
        metadata.clearRestoreCommon = ProbeClearRestoreCommon(resource);
    }
    return metadata;
}

D3D12_RENDER_TARGET_VIEW_DESC ScarlettDescriptorBridge::MakeNullRtvDesc(const D3D12_RENDER_TARGET_VIEW_DESC* reconciled) const noexcept
{
    D3D12_RENDER_TARGET_VIEW_DESC nullDesc{};
    nullDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (IsTypelessDxgiFormat(fmt) || IsDepthStencilDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsRenderTarget(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    nullDesc.Format = fmt;
    nullDesc.Texture2D = {0u, 0u};
    return nullDesc;
}

D3D12_DEPTH_STENCIL_VIEW_DESC ScarlettDescriptorBridge::MakeNullDsvDesc(const D3D12_DEPTH_STENCIL_VIEW_DESC* reconciled) const noexcept
{
    D3D12_DEPTH_STENCIL_VIEW_DESC nullDesc{};
    nullDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : DXGI_FORMAT_D32_FLOAT;
    if (IsTypelessDxgiFormat(fmt) || !view_reconcile_detail::SupportsDepthStencil(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_D32_FLOAT;
    }
    nullDesc.Format = fmt;
    nullDesc.Flags = D3D12_DSV_FLAG_NONE;
    nullDesc.Texture2D = {0u};
    return nullDesc;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC ScarlettDescriptorBridge::MakeNullUavDesc(
    const D3D12_RESOURCE_DESC& plannedDesc, const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled) const noexcept
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC nullDesc{};
    if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (reconciled && reconciled->ViewDimension == D3D12_UAV_DIMENSION_BUFFER)) {
        nullDesc.Format = DXGI_FORMAT_R32_UINT;
        nullDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        nullDesc.Buffer = {0ull, 1u, 0u, 0ull, D3D12_BUFFER_UAV_FLAG_NONE};
        return nullDesc;
    }
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : plannedDesc.Format;
    if (fmt == DXGI_FORMAT_UNKNOWN || IsTypelessDxgiFormat(fmt) || view_reconcile_detail::IsSrgbDxgiFormat(fmt) ||
        IsDepthStencilDxgiFormat(fmt) || !view_reconcile_detail::SupportsTypedUavStore(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return descriptor_bridge_detail::NullTextureUav(plannedDesc, reconciled, fmt);
}

D3D12_SHADER_RESOURCE_VIEW_DESC ScarlettDescriptorBridge::MakeNullSrvDesc(
    const D3D12_RESOURCE_DESC& plannedDesc, const D3D12_SHADER_RESOURCE_VIEW_DESC* reconciled) const noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
    nullDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (plannedDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (reconciled && reconciled->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)) {
        nullDesc.Format = DXGI_FORMAT_R32_UINT;
        nullDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        nullDesc.Buffer = {0ull, 1u, 0u, D3D12_BUFFER_SRV_FLAG_NONE};
        return nullDesc;
    }
    DXGI_FORMAT fmt = (reconciled && reconciled->Format != DXGI_FORMAT_UNKNOWN)
        ? reconciled->Format : plannedDesc.Format;
    if (fmt == DXGI_FORMAT_UNKNOWN || IsTypelessDxgiFormat(fmt) || IsDepthStencilDxgiFormat(fmt) ||
        !view_reconcile_detail::SupportsShaderResource(*device_.Get(), fmt)) {
        fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return descriptor_bridge_detail::NullTextureSrv(plannedDesc, reconciled, fmt);
}

D3D12_SHADER_RESOURCE_VIEW_DESC ScarlettDescriptorBridge::MakeNullDeferredTexSrvDesc(
    const DeferredUmaTexMirrorDesc& d) noexcept
{
    D3D12_SHADER_RESOURCE_VIEW_DESC nullDesc{};
    nullDesc.Shader4ComponentMapping = d.shader4ComponentMapping
        ? d.shader4ComponentMapping : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    // Preserve integer return type on NULL descriptors so Texture2D<uint/int> never samples float UNORM,
    // and preserve _SRGB on sRGB textures so linear mid-gray (0xBC -> 0.503) is sampled cleanly.
    if (srv_backing::IsIntegerUmaSrvFormat(d.viewFmt)) {
        nullDesc.Format = d.viewFmt;
    } else if (view_reconcile_detail::IsSrgbDxgiFormat(d.viewFmt)) {
        nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    } else {
        nullDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    D3D12_SRV_DIMENSION dim = d.viewDim;
    if (dim == D3D12_SRV_DIMENSION_UNKNOWN) {
        if (d.expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
            dim = (d.depthOrArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
        } else if (d.expectedDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
            dim = D3D12_SRV_DIMENSION_TEXTURE3D;
        } else {
            dim = (d.depthOrArray > 1u) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
        }
    }
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:        nullDesc.ViewDimension = dim; nullDesc.Texture1D = {0u, 1u, 0.0f}; break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   nullDesc.ViewDimension = dim; nullDesc.Texture1DArray = {0u, 1u, 0u, 1u, 0.0f}; break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:   nullDesc.ViewDimension = dim; nullDesc.Texture2DArray = {0u, 1u, 0u, 6u, 0u, 0.0f}; break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:        nullDesc.ViewDimension = dim; nullDesc.Texture3D = {0u, 1u, 0.0f}; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:      nullDesc.ViewDimension = dim; nullDesc.TextureCube = {0u, 1u, 0.0f}; break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: nullDesc.ViewDimension = dim; nullDesc.TextureCubeArray = {0u, 1u, 0u, 1u, 0.0f}; break;
    default: nullDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; nullDesc.Texture2D = {0u, 1u, 0u, 0.0f}; break;
    }
    return nullDesc;
}

ID3D12Resource* ScarlettDescriptorBridge::ResolveNeutralDeferredTexResource(
    D3D12_SRV_DIMENSION dim, DXGI_FORMAT srvFmt) const noexcept
{
    const bool isSrgb = (srvFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    if (!device_ || (srvFmt != DXGI_FORMAT_R8G8B8A8_UNORM && !isSrgb)) return nullptr;
    if (!neutralTexInit_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(neutralTexMutex_);
        if (!neutralTexInit_.load(std::memory_order_relaxed)) {
            static const bool s_magenta = []() noexcept -> bool {
                char buf[16]{};
                const DWORD len = ::GetEnvironmentVariableA("PC_COMPAT_D3D12_NULL_MAGENTA", buf, static_cast<DWORD>(sizeof(buf)));
                return len > 0u && buf[0] != '0';
            }();
            // Keep RGB at neutral mid-gray (0.5 linear) so YCbCr/opaque surfaces never
            // decode black as neon green, while setting alpha=0 so un-streamed alpha-cutout
            // foliage/decals stay transparent instead of rendering solid cardboard boxes.
            const uint8_t pixelUnorm[4] = {
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x80u},
                s_magenta ? uint8_t{0x00u} : uint8_t{0x80u},
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x80u},
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x00u},
            };
            // sRGB mid-gray 0xBC (188/255) decodes in HW sRGB->linear to 0.5029 (~0.5 linear).
            const uint8_t pixelSrgb[4] = {
                s_magenta ? uint8_t{0xFFu} : uint8_t{0xBCu},
                s_magenta ? uint8_t{0x00u} : uint8_t{0xBCu},
                s_magenta ? uint8_t{0xFFu} : uint8_t{0xBCu},
                s_magenta ? uint8_t{0xFFu} : uint8_t{0x00u},
            };
            // Primary path (works on discrete GPUs like RTX 4070, UMA, and WARP):
            // Create DEFAULT-heap 1x1 textures (UNORM + SRGB) and upload once via COPY (fallback DIRECT) queue.
            auto initDefaultNeutralTextures = [&]() noexcept -> bool {
                using descriptor_bridge_detail::NeutralTextureUpload;
                // Install the owner before Execute so a fallback can never drop
                // a recording that is live on the private queue.
                neutralTexUpload_ = descriptor_bridge_detail::PrepareNeutralTextureUpload(
                    device_.Get(), pixelUnorm, pixelSrgb);
                if (!neutralTexUpload_) return false;
                ID3D12CommandList* const lists[1] = {neutralTexUpload_->list.Get()};
                neutralTexUpload_->queue->ExecuteCommandLists(1u, lists);

                auto completed = descriptor_bridge_detail::TakeCompletedNeutralTextureUpload(
                    neutralTexUpload_, device_.Get(), NeutralTextureUpload::kWaitMs);
                if (!completed) return false;
                neutralTex1D_ = std::move(completed->textures[0]);
                neutralTex2D_ = std::move(completed->textures[1]);
                neutralTex2DArray6_ = std::move(completed->textures[2]);
                neutralTex3D_ = std::move(completed->textures[3]);
                neutralTex1DSrgb_ = std::move(completed->textures[4]);
                neutralTex2DSrgb_ = std::move(completed->textures[5]);
                neutralTex2DArray6Srgb_ = std::move(completed->textures[6]);
                neutralTex3DSrgb_ = std::move(completed->textures[7]);
                return true;
            };
            if (!initDefaultNeutralTextures()) {
                // Try CPU-backed placeholders if the DEFAULT upload was unavailable or unproven.
                auto createTinyTex = [&](D3D12_RESOURCE_DIMENSION resDim, UINT16 depthOrArray, DXGI_FORMAT fmt, const uint8_t px[4]) noexcept -> ComPtr<ID3D12Resource> {
                    D3D12_RESOURCE_DESC desc{};
                    desc.Dimension = resDim;
                    desc.Width = 1ull;
                    desc.Height = 1u;
                    desc.DepthOrArraySize = depthOrArray;
                    desc.MipLevels = 1u;
                    desc.Format = fmt;
                    desc.SampleDesc = {1u, 0u};
                    const D3D12_RANGE noRead{0u, 0u};
                    for (D3D12_CPU_PAGE_PROPERTY cpuProp : {D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE}) {
                        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_CUSTOM, cpuProp, D3D12_MEMORY_POOL_L0, 1u, 1u};
                        ComPtr<ID3D12Resource> tex;
                        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                    IID_PPV_ARGS(tex.GetAddressOf()))) || !tex) continue;
                        const UINT subCount = (resDim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 1u : static_cast<UINT>(depthOrArray);
                        bool ok = true;
                        for (UINT sub = 0u; sub < subCount && ok; ++sub) {
                            if (FAILED(tex->Map(sub, &noRead, nullptr))) { ok = false; break; }
                            ok = SUCCEEDED(tex->WriteToSubresource(sub, nullptr, px, 4u, 4u));
                            tex->Unmap(sub, nullptr);
                        }
                        if (ok) return tex;
                    }
                    return {};
                };
                neutralTex1D_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, pixelUnorm);
                neutralTex2D_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, pixelUnorm);
                neutralTex2DArray6_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 6u, DXGI_FORMAT_R8G8B8A8_UNORM, pixelUnorm);
                neutralTex3D_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, pixelUnorm);
                neutralTex1DSrgb_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE1D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, pixelSrgb);
                neutralTex2DSrgb_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, pixelSrgb);
                neutralTex2DArray6Srgb_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 6u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, pixelSrgb);
                neutralTex3DSrgb_ = createTinyTex(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 1u, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, pixelSrgb);
            }
            neutralTexInit_.store(true, std::memory_order_release);
        }
    }
    switch (dim) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:   return isSrgb ? neutralTex1DSrgb_.Get() : neutralTex1D_.Get();
    case D3D12_SRV_DIMENSION_TEXTURE3D:        return isSrgb ? neutralTex3DSrgb_.Get() : neutralTex3D_.Get();
    case D3D12_SRV_DIMENSION_TEXTURE2D:        return isSrgb ? neutralTex2DSrgb_.Get() : neutralTex2D_.Get();
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: return isSrgb ? neutralTex2DArray6Srgb_.Get() : neutralTex2DArray6_.Get();
    default:                                   return nullptr;
    }
}

const D3D12_UNORDERED_ACCESS_VIEW_DESC* ScarlettDescriptorBridge::ClampUavDescToResource(
    const D3D12_RESOURCE_DESC& resDesc, const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
    D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc) noexcept
{
    if (!inDesc) return nullptr;
    outDesc = *inDesc;
    if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return &outDesc;
    if (outDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        view_reconcile_detail::SynthesizeUavDesc(resDesc, outDesc.Format, outDesc);
        return &outDesc;
    }
    const UINT mips = resDesc.MipLevels ? static_cast<UINT>(resDesc.MipLevels) : 1u;
    const UINT arraySize = resDesc.DepthOrArraySize ? static_cast<UINT>(resDesc.DepthOrArraySize) : 1u;
    const bool singlePlane = resDesc.Format != DXGI_FORMAT_R24G8_TYPELESS &&
                             resDesc.Format != DXGI_FORMAT_R32G8X24_TYPELESS &&
                             resDesc.Format != DXGI_FORMAT_NV12;
    auto clampSliceRange = [](UINT& first, UINT& count, UINT limit) noexcept {
        if (first >= limit) first = limit - 1u;
        if (count == 0u) count = 1u;
        if (count != UINT_MAX && UINT64{first} + UINT64{count} > limit) count = limit - first;
    };
    switch (outDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (outDesc.Texture1D.MipSlice >= mips) outDesc.Texture1D.MipSlice = mips - 1u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        if (outDesc.Texture1DArray.MipSlice >= mips) outDesc.Texture1DArray.MipSlice = mips - 1u;
        clampSliceRange(outDesc.Texture1DArray.FirstArraySlice, outDesc.Texture1DArray.ArraySize, arraySize);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (outDesc.Texture2D.MipSlice >= mips) outDesc.Texture2D.MipSlice = mips - 1u;
        if (singlePlane) outDesc.Texture2D.PlaneSlice = 0u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        if (outDesc.Texture2DArray.MipSlice >= mips) outDesc.Texture2DArray.MipSlice = mips - 1u;
        clampSliceRange(outDesc.Texture2DArray.FirstArraySlice, outDesc.Texture2DArray.ArraySize, arraySize);
        if (singlePlane) outDesc.Texture2DArray.PlaneSlice = 0u;
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D:
        if (outDesc.Texture3D.MipSlice >= mips) outDesc.Texture3D.MipSlice = mips - 1u;
        clampSliceRange(outDesc.Texture3D.FirstWSlice, outDesc.Texture3D.WSize,
                        (std::max)(1u, arraySize >> outDesc.Texture3D.MipSlice));
        break;
    default: break;
    }
    return &outDesc;
}

// --- Copy, clear, fallback, tracked view, and UAV-shadow write helpers ---

HRESULT ScarlettDescriptorBridge::WriteSamplerX(const void* samplerInfo, SIZE_T dest, DecodeSampler decode, void* context)
{
    D3D12_SAMPLER_DESC desc{};
    HRESULT hr = decode ? decode(context, samplerInfo, desc) : E_NOTIMPL;
    if (hr == S_OK) hr = CreateSampler(&desc, {dest});
    if (hr != S_OK) Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, dest, 1);
    return hr;
}

HRESULT ScarlettDescriptorBridge::CopyDescriptorsX(UINT count, SIZE_T dest, UINT64 source, UINT type, bool allowRawMirrorCopy)
{
    if (type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || source > (std::numeric_limits<SIZE_T>::max)()) return E_INVALIDARG;
    return CopySimple(count, dest, static_cast<SIZE_T>(source), static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(type), true, allowRawMirrorCopy);
}

HRESULT ScarlettDescriptorBridge::CopyFromExternalRaw(UINT count, SIZE_T dest, UINT64 source, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (!ValidType(type) || source > (std::numeric_limits<SIZE_T>::max)()) return E_INVALIDARG;
    if (!count) return S_OK;
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) return E_NOTIMPL;
    std::shared_lock lock(mutex_);
    const Span to = FindCpu(type, dest, count);
    if (!to.heap) return E_INVALIDARG;
    // Only a title mirror can retain these bytes for the existing raw decoder.
    if (!to.heap->mirrorXboxCpu_) return E_NOTIMPL;

    const UINT stride = to.heap->cpuRanges_[0].increment;
    const Range rawSource{source, stride, count};
    if (!rawSource.Valid() || rawSource.Bytes() > (std::numeric_limits<SIZE_T>::max)() ||
        rawSource.Bytes() - 1u > (std::numeric_limits<SIZE_T>::max)() - source) {
        return E_INVALIDARG;
    }
    // A rejected descriptor copy must not be retried as raw memory. Recheck
    // all CPU ranges under the heap lock, including partial and misaligned spans.
    for (const Heap* heap : heaps_) {
        if (!heap) continue;
        for (const Range& registered : heap->cpuRanges_) {
            if (rawSource.Overlaps(registered)) return E_INVALIDARG;
        }
    }

    const SIZE_T bytes = static_cast<SIZE_T>(rawSource.Bytes());
    if (!CanMirror(to, count > 1u)) return E_ACCESSDENIED;
    // External title memory can alias the destination through a different VA.
    // Read the entire source before clearing or replacing any destination slot.
    const std::unique_ptr<std::byte[]> snapshot(new (std::nothrow) std::byte[bytes]);
    if (!snapshot) return E_OUTOFMEMORY;
    if (!descriptor_bridge_detail::SehCopyMemory(
            snapshot.get(), reinterpret_cast<const void*>(static_cast<SIZE_T>(source)), bytes)) {
        return E_ACCESSDENIED;
    }
    for (UINT i = 0; i < count; ++i) {
        const auto slotBytes = reinterpret_cast<UINT64>(snapshot.get() + SIZE_T{i} * stride);
        if (!WriteFallbackSlot(*to.heap, to.index + i, slotBytes, stride)) return E_ACCESSDENIED;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::CopyDescriptors(UINT destCount, const D3D12_CPU_DESCRIPTOR_HANDLE* destStarts, const UINT* destSizes,
                         UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                         const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (!ValidType(type) || (destCount && !destStarts) || (sourceCount && !sourceStarts)) return E_INVALIDARG;
    try {
        std::vector<Span> dest, source;
        UINT64 destTotal = 0, sourceTotal = 0;
        BridgeSharedLockGuard lock(*this);
        if (!FindRanges(type, destCount, destStarts, destSizes, dest, destTotal) ||
            !FindRanges(type, sourceCount, sourceStarts, sourceSizes, source, sourceTotal) ||
            destTotal != sourceTotal) return E_INVALIDARG;
        for (size_t i = 0; i < dest.size(); ++i) {
            for (size_t j = 0; j < i; ++j) if (Overlaps(dest[i], dest[j])) return E_INVALIDARG;
            for (const Span& from : source) if (Overlaps(dest[i], from)) return E_INVALIDARG;
        }
        auto walk = [&](auto visit) {
            size_t from = 0;
            UINT consumed = 0;
            for (Span to : dest) {
                while (to.count) {
                    const Span& current = source[from];
                    const UINT count = (std::min)(to.count, current.count - consumed);
                    if (!visit(Span{to.heap, to.index, count}, Span{current.heap, current.index + consumed, count})) return false;
                    to.index += count;
                    to.count -= count;
                    consumed += count;
                    if (consumed == current.count) { ++from; consumed = 0; }
                }
            }
            return true;
        };
        if (!walk([](const Span& to, const Span& from) { return to.heap->nodeMask_ == from.heap->nodeMask_; })) return E_INVALIDARG;
        const bool requireBatchPreProbe = (dest.size() > 1u);
        for (const Span& to : dest) if (!CanMirror(to, requireBatchPreProbe)) return E_ACCESSDENIED;
        // Preflight every source before publishing any destination range. A bad
        // token at the end must not leave a prefix of the copy in the destination.
        for (const Span& from : source) {
            if (const HRESULT hr = PrepareCopySource(from, true); FAILED(hr)) return hr;
        }
        return walk([&](const Span& to, const Span& from) { return Copy(to, from); }) ? S_OK : E_ACCESSDENIED;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void ScarlettDescriptorBridge::Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T start, UINT count)
{
    BridgeSharedLockGuard lock(*this);
    ClearInitialized(FindCpu(type, start, count));
}

void ScarlettDescriptorBridge::CopyNullRawTwinRange(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dstStart, UINT count) const noexcept
{
    if (dstStart.ptr == 0u || count == 0u || heap.nullRawDescriptor_.ptr == 0u || heap.nullRawHeapCount_ == 0u) return;
    const UINT inc = heap.cpuRanges_[1].increment;
    for (UINT offset = 0u, remaining = count; remaining > 0u;) {
        const UINT chunk = (std::min)(remaining, heap.nullRawHeapCount_);
        device_->CopyDescriptorsSimple(chunk, {dstStart.ptr + SIZE_T{offset} * inc},
                                       heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        offset += chunk;
        remaining -= chunk;
    }
}

void ScarlettDescriptorBridge::WriteRawTwinCbvToHandles(const Heap& heap,
                              const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                              D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                              D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis) const noexcept
{
    (void)heap;
    if (dstRawStaging.ptr == 0u && dstRawVis.ptr == 0u) return;
    const D3D12_CONSTANT_BUFFER_VIEW_DESC* const effectiveDesc =
        (desc != nullptr && desc->BufferLocation != 0ull) ? desc : nullptr;
    if (dstRawStaging.ptr != 0u) {
        device_->CreateConstantBufferView(effectiveDesc, dstRawStaging);
        if (dstRawVis.ptr != 0u) {
            device_->CopyDescriptorsSimple(1u, dstRawVis, dstRawStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    } else {
        device_->CreateConstantBufferView(effectiveDesc, dstRawVis);
    }
}

ScarlettDescriptorBridge::ViewRangeLocks::ViewRangeLocks(const Span& span)
    : ViewRangeLocks(span, Span{})
{
}

ScarlettDescriptorBridge::ViewRangeLocks::ViewRangeLocks(const Span& first, const Span& second)
{
    if (!second.heap || first.heap == second.heap) {
        first_.Lock(first, second);
    } else if (std::less<Heap*>{}(first.heap, second.heap)) {
        first_.Lock(first, Span{});
        second_.Lock(second, Span{});
    } else {
        first_.Lock(second, Span{});
        second_.Lock(first, Span{});
    }
}

void ScarlettDescriptorBridge::ViewRangeLocks::StripeSet::Lock(const Span& first, const Span& second)
{
    if (!first.heap || !first.heap->viewStripes_) return;
    heap = first.heap;
    std::array<uint64_t, kNativeViewStripeCount / 64u> requested{};
    const auto addRange = [&](const Span& span) {
        const UINT count = (std::min)(span.count, kNativeViewStripeCount);
        for (UINT i = 0u; i < count; ++i) {
            const UINT stripe = (span.index + i) & (kNativeViewStripeCount - 1u);
            requested[stripe >> 6u] |= 1ull << (stripe & 63u);
        }
    };
    addRange(first);
    addRange(second);
    for (UINT word = 0u; word < requested.size(); ++word) {
        uint64_t bits = requested[word];
        while (bits != 0ull) {
            const UINT bit = static_cast<UINT>(std::countr_zero(bits));
            heap->ViewStripe(word * 64u + bit).mutex.lock();
            held[word] |= 1ull << bit;
            bits &= bits - 1ull;
        }
    }
}

ScarlettDescriptorBridge::ViewRangeLocks::StripeSet::~StripeSet()
{
    if (!heap) return;
    for (UINT word = static_cast<UINT>(held.size()); word-- != 0u;) {
        uint64_t bits = held[word];
        while (bits != 0ull) {
            const UINT bit = 63u - static_cast<UINT>(std::countl_zero(bits));
            heap->ViewStripe(word * 64u + bit).mutex.unlock();
            bits &= ~(1ull << bit);
        }
    }
}

bool ScarlettDescriptorBridge::HasUnpublishedNativeSlots(const Span& span) noexcept
{
    for (UINT i = 0u; i < span.count; ++i) {
        const UINT slot = span.index + i;
        if (span.heap->IsPendingRawDirty(slot) || span.heap->IsDirty(slot)) return true;
    }
    return false;
}

void ScarlettDescriptorBridge::CopyViewMetadata(const Span& dest, const Span& source) const
{
    if (!dest.heap->viewStripes_) return;
    for (UINT i = 0; i < dest.count; ++i) {
        const UINT from = source.index + i, to = dest.index + i;
        const UINT64 sourceKey = source.heap->slotQuickKeys_[from].load(std::memory_order_acquire);
        const UINT64 destKey = dest.heap->slotQuickKeys_[to].load(std::memory_order_acquire);
        if ((sourceKey & kUniqueNativeViewKeyBit) != 0ull && sourceKey == destKey) {
            dest.heap->SetEncodedStride(to, source.heap->GetSlotEncodedStride(from));
            continue;
        }
        if (sourceKey || destKey) {
            std::shared_ptr<const NativeView> view;
            if (sourceKey) {
                auto& stripe = source.heap->ViewStripe(from);
                if (const auto found = stripe.views.find(from); found != stripe.views.end()) view = found->second;
            }
            std::shared_ptr<const NativeView> displaced;
            {
                auto& stripe = dest.heap->ViewStripe(to);
                if (view) {
                    const uint64_t expectedKey = view->key ? view->key : 1u;
                    const auto existing = stripe.views.find(to);
                    if (existing != stripe.views.end() && existing->second.get() == view.get()) {
                        if (destKey != expectedKey) dest.heap->slotQuickKeys_[to].store(expectedKey, std::memory_order_release);
                    } else {
                        displaced = StoreNativeViewLocked(*dest.heap, to, view);
                        dest.heap->slotQuickKeys_[to].store(expectedKey, std::memory_order_release);
                    }
                } else {
                    displaced = ResetNativeViewLocked(*dest.heap, to);
                }
            }
            displaced.reset();
        }
        dest.heap->SetEncodedStride(to, source.heap->GetSlotEncodedStride(from));
    }
}

template<class Desc>
HRESULT ScarlettDescriptorBridge::WriteTrackedViewImpl(const Span& span,
                         ID3D12Resource* resource, ID3D12Resource* counter, const Desc* desc,
                         UavShadowEntry unalignedShadowEntry, UINT encodedStrideOverride,
                         BufferViewProjection projection, const UmaBackingSpan& umaBacking)
{
    constexpr bool unordered = std::is_same_v<Desc, D3D12_UNORDERED_ACCESS_VIEW_DESC>;
    const UINT encodedStride = [&]() {
        if constexpr (unordered) {
            return PublishedUavStride(resource, counter, desc, encodedStrideOverride, &unalignedShadowEntry);
        } else {
            return stride_layout::PublishedStride(
                encodedStrideOverride != 0u ? encodedStrideOverride : ViewStride(desc), resource != nullptr);
        }
    }();
    Desc rawConvertedDesc{};
    if constexpr (unordered) {
        if (!counter && !unalignedShadowEntry.shadowResource &&
            !PrepareRawBufferView(resource, desc, rawConvertedDesc, unalignedShadowEntry)) {
            return E_OUTOFMEMORY;
        }
    } else if (!unalignedShadowEntry.shadowResource &&
               !PrepareRawBufferView(resource, desc, rawConvertedDesc, unalignedShadowEntry)) {
        return E_OUTOFMEMORY;
    }
    if (unalignedShadowEntry.shadowResource && projection.token) {
        unalignedShadowEntry.projection = projection;
    }
    struct RecentViewEntry { uint64_t key = 0ull; std::weak_ptr<const NativeView> view; };
    constexpr size_t kRecentViewSlots = 64u;
    thread_local std::array<RecentViewEntry, kRecentViewSlots> recentViews;
    auto& heap = *span.heap;
    const UINT index = span.index;
    auto& recentSlot = recentViews[(index ^ static_cast<UINT>(heap.heapId_ * 17u)) & (kRecentViewSlots - 1u)];
    const UINT byteCount = heap.cpuRanges_[1].increment;
    const auto native = heap.CpuAt(index);
    auto& stripe = heap.ViewStripe(index);
    const bool useCpuMirror = cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        heap.mirrorXboxCpu_ && heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    CpuMirrorToken mirrorToken{};
    bool hasMirrorToken = false, zeroMirrorAlias = false;
    uint64_t mirrorEvictEpoch = 0ull;
    auto ensureMirrorToken = [&]() {
        if (!useCpuMirror || hasMirrorToken || zeroMirrorAlias) return;
        if (!resource && !desc) { zeroMirrorAlias = true; return; }
        auto* shadowPtr = unalignedShadowEntry.shadowResource ? &unalignedShadowEntry : nullptr;
        if constexpr (unordered) {
            hasMirrorToken = InternUavMirrorToken(resource, counter, desc, encodedStride, mirrorToken, shadowPtr,
                false, projection.token ? projection.titleVa : 0ull, projection.token,
                projection.counterToken, true, projection.token ? 0ull : projection.titleVa);
        } else {
            hasMirrorToken = InternSrvMirrorToken(resource, desc, encodedStride, mirrorToken, shadowPtr,
                SrvMirrorTokenUsage::Title, 0ull, projection.token ? projection.titleVa : 0ull,
                projection.token, umaBacking, projection.token ? 0ull : projection.titleVa);
        }
        if (hasMirrorToken) mirrorEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        else zeroMirrorAlias = true;
    };
    Desc normalizedDesc{};
    if (desc) {
        if constexpr (unordered) normalizedDesc = NormalizeUavDesc(*desc);
        else normalizedDesc = NormalizeSrvDesc(*desc);
    }
    auto matches = [&](const NativeView& view) {
        if (view.resource.Get() != resource || view.counter.Get() != counter || view.unordered != unordered ||
            view.projection != projection || view.umaBacking != umaBacking || umaBacking.IsRetired() ||
            !desc || heap.GetSlotEncodedStride(index) != encodedStride) {
            return false;
        }
        if constexpr (unordered) {
            const D3D12_UNORDERED_ACCESS_VIEW_DESC normView = NormalizeUavDesc(view.uav);
            return std::memcmp(&normView, &normalizedDesc, sizeof(normalizedDesc)) == 0;
        } else {
            const D3D12_SHADER_RESOURCE_VIEW_DESC normView = NormalizeSrvDesc(view.srv);
            return std::memcmp(&normView, &normalizedDesc, sizeof(normalizedDesc)) == 0;
        }
    };
    auto mirrorTokenAlreadyPublished = [&](const NativeView& view) noexcept -> bool {
        if (!useCpuMirror || !view.hasMirrorToken || unalignedShadowEntry.shadowResource ||
            heap.cpuRanges_[0].increment < sizeof(CpuMirrorToken) ||
            cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) != view.mirrorRecordEvictEpoch) {
            return false;
        }
        auto* const sigs = heap.lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
        const bool sigMatches = (!sigs || index >= heap.lastSyncedTokenSigCount_ ||
            sigs[index].load(std::memory_order_acquire) == view.mirrorTokenSig);
        CpuMirrorToken currentTok{};
        return sigMatches && ReadCpuMirrorSlotToken(heap, index, currentTok) &&
            std::memcmp(&currentTok, view.mirrorTokenBytes.data(), sizeof(CpuMirrorToken)) == 0;
    };
    auto publishBytes = [&](const NativeView& view) {
        if (!heap.mirrorXboxCpu_) return true;
        auto* mirror = reinterpret_cast<void*>(static_cast<SIZE_T>(heap.cpuRanges_[0].At(index)));
        if (!useCpuMirror) return descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount);
        const UINT aliasInc = heap.cpuRanges_[0].increment;
        if (view.hasMirrorToken && !unalignedShadowEntry.shadowResource && aliasInc >= sizeof(CpuMirrorToken) &&
            cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == view.mirrorRecordEvictEpoch) {
            if (!mirrorTokenAlreadyPublished(view)) {
                CpuMirrorToken cachedTok{};
                std::memcpy(&cachedTok, view.mirrorTokenBytes.data(), sizeof(CpuMirrorToken));
                if (!WriteCpuMirrorSlotToken(heap, index, cachedTok)) return false;
                if (index < heap.lastSyncedTokenSigCount_) heap.StoreLastSyncedTokenSig(index, view.mirrorTokenSig);
            }
            if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) heap.ClearDeferredTexPending(index);
            return true;
        }
        ensureMirrorToken();
        if (hasMirrorToken && aliasInc >= sizeof(CpuMirrorToken)) {
            if (!WriteCpuMirrorSlotToken(heap, index, mirrorToken)) return false;
        } else if (zeroMirrorAlias) {
            if (!descriptor_bridge_detail::SehZeroMemory(mirror, aliasInc)) return false;
        } else if (!descriptor_bridge_detail::SehCopyMemory(mirror, view.bytes.data(), byteCount)) {
            return false;
        }
        if (index < heap.lastSyncedTokenSigCount_) {
            heap.StoreLastSyncedTokenSig(index, hasMirrorToken ? ComputeCpuMirrorTokenSig(mirrorToken) : 0ull);
        }
        if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) heap.ClearDeferredTexPending(index);
        return true;
    };
    const bool lazy = desc && byteCount <= 64u;
    const uint64_t curQuickKey = lazy ? heap.slotQuickKeys_[index].load(std::memory_order_acquire) : 0ull;
    auto cached = (curQuickKey != 0ull && curQuickKey == recentSlot.key) ? recentSlot.view.lock() : nullptr;
    if (!unalignedShadowEntry.shadowResource && cached && curQuickKey == cached->key && !heap.IsDirty(index) &&
        heap.initialized_[index].load(std::memory_order_acquire) == Heap::kSlotStateNative && matches(*cached)) {
        if (!heap.mirrorXboxCpu_) {
            if (!publishBytes(*cached)) return E_ACCESSDENIED;
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
        if (mirrorTokenAlreadyPublished(*cached)) {
            if (heap.deferredTexPendingCount_.load(std::memory_order_acquire) != 0ull) heap.ClearDeferredTexPending(index);
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
    }
    std::shared_ptr<const NativeView> displacedView;
    HRESULT writeHr = S_OK;
    {
        std::lock_guard lock(stripe.mutex);
        if (umaBacking.IsRetired()) return HRESULT_FROM_WIN32(ERROR_RETRY);
        const auto old = stripe.views.find(index);
        if (!unalignedShadowEntry.shadowResource && lazy &&
            old != stripe.views.end() && old->second->key && !heap.IsDirty(index) &&
            heap.initialized_[index].load(std::memory_order_acquire) == Heap::kSlotStateNative && matches(*old->second)) {
            if (!publishBytes(*old->second)) return E_ACCESSDENIED;
            recentSlot.key = old->second->key;
            recentSlot.view = old->second;
            descriptor_bridge_detail::CountBridgeSrvWriteDedupHit();
            return S_OK;
        }
        // Staging-only heaps can later feed CopyDescriptors into a direct slot.
        const bool retain = lazy || stride_layout::IsTextureUav(encodedStride) ||
            ((index < heap.DirectVisibleCount() || heap.dynamicPool_) && (resource || counter));
        std::shared_ptr<NativeView> view;
        if (retain) {
            try {
                view = std::make_shared<NativeView>();
                view->resource = resource;
                view->counter = counter;
                view->unordered = unordered;
                view->projection = projection;
                view->umaBacking = umaBacking;
                SetNativeViewShadowSource(*view, unalignedShadowEntry);
            } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
        }
        // Replace the descriptor and its metadata under the same view stripe,
        // after all prerequisites for the new view have succeeded.
        ClearPendingRawSlot(heap, index);
        heap.ClearSlotViewMetadata(index);
        if (view) {
            heap.slotQuickKeys_[index].store(0u, std::memory_order_release);
            heap.SetDirty(index, false);
        } else {
            displacedView = ResetNativeViewLocked(heap, index);
        }
        UavShadowEntry rawTwinShadow{};
        if constexpr (unordered) {
            device_->CreateUnorderedAccessView(resource, counter, desc, native);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinUavToHandles(heap, resource, desc, heap.RawTwinStagingCpuAt(index), {}, nullptr, &rawTwinShadow);
            }
        } else {
            device_->CreateShaderResourceView(resource, desc, native);
            if (heap.HasRawTwinStaging()) {
                WriteRawTwinSrvToHandles(heap, resource, desc, heap.RawTwinStagingCpuAt(index), {}, nullptr, &rawTwinShadow);
                if (!rawTwinShadow.shadowResource && resource && desc &&
                    desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                    desc->Format != DXGI_FORMAT_UNKNOWN && desc->Buffer.StructureByteStride == 0u &&
                    (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0u) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
                    UINT64 startBytes = 0ull, spanBytes = 0ull;
                    bool needsShadow = false;
                    if (TryBuildRawTwinBufferSrvDesc(*desc, rawDesc, startBytes, spanBytes, needsShadow) &&
                        !needsShadow) {
                        const auto resDesc = resource->GetDesc();
                        if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                            startBytes < resDesc.Width) {
                            const UINT64 remaining = (resDesc.Width - startBytes) / 4ull;
                            if (remaining > rawDesc.Buffer.NumElements &&
                                remaining <= UINT64{UINT_MAX}) {
                                rawDesc.Buffer.NumElements = static_cast<UINT>(remaining);
                                device_->CreateShaderResourceView(
                                    resource, &rawDesc, heap.RawTwinStagingCpuAt(index));
                            }
                        }
                    }
                }
            }
        }
        SetRawTwinShadowProjection(rawTwinShadow, unalignedShadowEntry, projection);
        if (!unalignedShadowEntry.shadowResource && rawTwinShadow.shadowResource) {
            unalignedShadowEntry = std::move(rawTwinShadow);
            rawTwinShadow = {};
        }
        ensureMirrorToken();
        const bool published = Publish(span, (useCpuMirror && hasMirrorToken) ? &mirrorToken : nullptr,
                                       useCpuMirror && zeroMirrorAlias);
        if (published && unalignedShadowEntry.shadowResource) {
            UpdateSlotShadowLocked(heap, index, std::move(unalignedShadowEntry), std::move(rawTwinShadow));
        }
        if (view) {
            if (!published) {
                displacedView = ResetNativeViewLocked(heap, index);
                heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
                writeHr = E_ACCESSDENIED;
            } else {
                if constexpr (unordered) { if (desc) view->uav = normalizedDesc; }
                else if (desc) { view->srv = normalizedDesc; }
                if (useCpuMirror && hasMirrorToken) {
                    std::memcpy(view->mirrorTokenBytes.data(), &mirrorToken, sizeof(CpuMirrorToken));
                    view->mirrorTokenSig = ComputeCpuMirrorTokenSig(mirrorToken);
                    view->mirrorRecordEvictEpoch = mirrorEvictEpoch;
                    view->hasMirrorToken = true;
                }
                bool bytesCopied = false;
                if (lazy) {
                    bytesCopied = heap.mirrorRangeValidated_
                        ? (std::memcpy(view->bytes.data(), reinterpret_cast<const void*>(native.ptr), byteCount), true)
                        : descriptor_bridge_detail::SehCopyMemory(
                            view->bytes.data(), reinterpret_cast<const void*>(native.ptr), byteCount);
                }
                if (bytesCopied) {
                    view->key = nextNativeViewKey_.fetch_add(1u, std::memory_order_relaxed);
                    recentSlot.key = view->key;
                    recentSlot.view = view;
                }
                const uint64_t quickKey = view->key ? view->key : 1u;
                try {
                    displacedView = StoreNativeViewLocked(heap, index, std::move(view));
                    heap.slotQuickKeys_[index].store(quickKey, std::memory_order_release);
                } catch (const std::bad_alloc&) {
                    displacedView = ResetNativeViewLocked(heap, index);
                    writeHr = E_OUTOFMEMORY;
                }
            }
        } else if (!published) {
            heap.initialized_[index].store(Heap::kSlotStateUninitialized, std::memory_order_release);
            writeHr = E_ACCESSDENIED;
        }
        heap.SetEncodedStride(index, SUCCEEDED(writeHr) ? encodedStride : 0u);
    }
    displacedView.reset();
    return writeHr;
}

// The descriptor write dispatcher instantiates these calls in other translation units.
template HRESULT ScarlettDescriptorBridge::WriteTrackedViewImpl<D3D12_SHADER_RESOURCE_VIEW_DESC>(
    const Span&, ID3D12Resource*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
    UavShadowEntry, UINT, BufferViewProjection, const UmaBackingSpan&);
template HRESULT ScarlettDescriptorBridge::WriteTrackedViewImpl<D3D12_UNORDERED_ACCESS_VIEW_DESC>(
    const Span&, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
    UavShadowEntry, UINT, BufferViewProjection, const UmaBackingSpan&);

HRESULT ScarlettDescriptorBridge::WriteLooseSrv(D3D12_CPU_DESCRIPTOR_HANDLE dest, ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc, UavShadowEntry shadow, UINT encodedStrideOverride,
    UINT64 textureTitleAddr) noexcept
{
    const UINT encodedStride = stride_layout::PublishedStride(
        encodedStrideOverride != 0u ? encodedStrideOverride : ViewStride(desc), resource != nullptr);
    D3D12_SHADER_RESOURCE_VIEW_DESC rawConvertedDesc{};
    if (!shadow.shadowResource && !PrepareRawBufferView(resource, desc, rawConvertedDesc, shadow)) {
        return E_OUTOFMEMORY;
    }
    void* const mirrorDest = reinterpret_cast<void*>(dest.ptr);
    if (!resource && !desc) {
        if (!descriptor_bridge_detail::SehZeroMemory(mirrorDest, sizeof(CpuMirrorToken))) {
            return E_INVALIDARG;
        }
    } else {
        CpuMirrorToken token{};
        if (!InternSrvMirrorToken(resource, desc, encodedStride, token, shadow.shadowResource ? &shadow : nullptr,
                                  SrvMirrorTokenUsage::Title, 0ull, 0ull, 0ull, {}, textureTitleAddr)) {
            return E_OUTOFMEMORY;
        }
        if (!descriptor_bridge_detail::SehCopyMemory(mirrorDest, &token, sizeof(token))) {
            return E_INVALIDARG;
        }
    }
    if (PhaseProfileRuntimeEnabled()) {
        cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::WriteDecodedBufferView(
    const PendingRawMaterializeResult& result, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1u);
    if (!span.heap) {
        if (!IsLooseWritableMirrorDestLocked(dest.ptr)) return E_INVALIDARG;
        if (!result.projectionToken && !result.isUav && result.UmaBackingForPublish().begin == 0ull) {
            return WriteLooseSrv(dest, result.resource.Get(), &result.srvDesc, result.uavShadow, result.encodedStride);
        }
        CpuMirrorToken token{};
        if (!InternTokenFromPendingResult(result, token, SrvMirrorTokenUsage::PendingRawTitle)) return E_OUTOFMEMORY;
        if (!descriptor_bridge_detail::SehCopyMemory(reinterpret_cast<void*>(dest.ptr), &token, sizeof(token))) {
            return E_INVALIDARG;
        }
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
        }
        return S_OK;
    }
    if (!CanMirror(span)) return E_ACCESSDENIED;
    const auto projection = result.Projection();
    if (result.isUav) {
        return WriteTrackedViewImpl(span, result.resource.Get(), result.counter.Get(), &result.uavDesc,
            result.uavShadow, result.encodedStride, projection);
    }
    return WriteTrackedViewImpl(
        span, result.resource.Get(), nullptr, &result.srvDesc, result.uavShadow, result.encodedStride,
        projection, result.UmaBackingForPublish());
}

UINT ScarlettDescriptorBridge::FlushDirtySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept
{
    UINT flushed = 0u;
    if (count == 0u || index >= heap.LogicalCount() || heap.dirtySlots_.empty()) return 0u;
    const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
    const UINT last = index + clampedCount - 1u;
    const UINT firstWord = index >> 6u;
    const UINT lastWord = last >> 6u;
    const auto flushWord = [&](UINT word) {
        uint64_t dirty = heap.dirtySlots_[word].load(std::memory_order_acquire);
        if (dirty == 0ull) {
            if (heap.dirtySlotsL0Bits_ != nullptr && heap.dirtySlotsL0WordCount_ > 0u) {
                descriptor_bridge_detail::PruneDirtyWord(
                    heap.dirtySlotsL0Bits_.get(), heap.dirtySlotsL0WordCount_, word, heap.dirtySlots_[word]);
            }
            return;
        }
        while (dirty) {
            const UINT slot = (word << 6u) + static_cast<UINT>(std::countr_zero(dirty));
            dirty &= dirty - 1u;
            if (slot < index || slot > last) continue;
            auto& stripe = heap.ViewStripe(slot);
            std::lock_guard lock(stripe.mutex);
            if (!heap.IsDirty(slot)) continue;
            const auto found = stripe.views.find(slot);
            if (found == stripe.views.end() || !found->second) {
                heap.SetDirty(slot, false);
                continue;
            }
            const auto& view = *found->second;
            if (view.cbvSnapshot) device_->CreateConstantBufferView(&view.cbvSnapshot->desc, heap.CpuAt(slot));
            else if (view.unordered) device_->CreateUnorderedAccessView(view.resource.Get(), view.counter.Get(), &view.uav, heap.CpuAt(slot));
            else device_->CreateShaderResourceView(view.resource.Get(), &view.srv, heap.CpuAt(slot));
            if (slot < heap.DirectVisibleCount()) {
                device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))},
                                               heap.CpuAt(slot), heap.type_);
            }
            if (heap.HasRawTwinStaging() || (slot < heap.DirectVisibleCount() && heap.HasRawTwinSlot(slot))) {
                const D3D12_CPU_DESCRIPTOR_HANDLE rawStg = heap.RawTwinStagingCpuAt(slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE rawVis =
                    (slot < heap.DirectVisibleCount()) ? heap.RawTwinVisibleCpuAt(slot) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                UavShadowEntry rawTwinShadow{};
                if (view.cbvSnapshot) WriteRawTwinCbvToHandles(heap, &view.cbvSnapshot->desc, rawStg, rawVis);
                else if (view.unordered) WriteRawTwinUavToHandles(heap, view.resource.Get(), &view.uav, rawStg, rawVis, nullptr, &rawTwinShadow);
                else {
                    WriteRawTwinSrvToHandles(heap, view.resource.Get(), &view.srv, rawStg, rawVis, nullptr, &rawTwinShadow);
                    if (!rawTwinShadow.shadowResource && view.resource &&
                        view.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
                        view.srv.Format != DXGI_FORMAT_UNKNOWN &&
                        view.srv.Buffer.StructureByteStride == 0u &&
                        (view.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0u) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
                        UINT64 startBytes = 0ull, spanBytes = 0ull;
                        bool needsShadow = false;
                        if (TryBuildRawTwinBufferSrvDesc(view.srv, rawDesc, startBytes, spanBytes, needsShadow) &&
                            !needsShadow) {
                            const auto resDesc = view.resource->GetDesc();
                            if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                                startBytes < resDesc.Width) {
                                const UINT64 remaining = (resDesc.Width - startBytes) / 4ull;
                                if (remaining > rawDesc.Buffer.NumElements &&
                                    remaining <= UINT64{UINT_MAX}) {
                                    rawDesc.Buffer.NumElements = static_cast<UINT>(remaining);
                                    if (rawStg.ptr != 0u) {
                                        device_->CreateShaderResourceView(view.resource.Get(), &rawDesc, rawStg);
                                    }
                                    if (rawVis.ptr != 0u) {
                                        device_->CreateShaderResourceView(view.resource.Get(), &rawDesc, rawVis);
                                    }
                                }
                            }
                        }
                    }
                }
                if (rawTwinShadow.shadowResource && !view.viewAddressSource) {
                    rawTwinShadow.projection = view.projection;
                }
                AttachRawTwinShadowLocked(heap, slot, std::move(rawTwinShadow));
            }
            heap.SetDirty(slot, false);
            heap.BumpTableMutationGen(slot, 1u);
            ++flushed;
        }
    };
    try {
        if (heap.dirtySlotsL0Bits_ != nullptr && heap.dirtySlotsL0WordCount_ > 0u &&
            (lastWord - firstWord) >= 16u) {
            const UINT firstL0 = firstWord >> 6u;
            const UINT lastL0 = (std::min)(lastWord >> 6u, heap.dirtySlotsL0WordCount_ - 1u);
            for (UINT l0 = firstL0; l0 <= lastL0; ++l0) {
                uint64_t l0Bits = heap.dirtySlotsL0Bits_[l0].load(std::memory_order_acquire);
                while (l0Bits != 0ull) {
                    const UINT w = (l0 << 6u) + static_cast<UINT>(std::countr_zero(l0Bits));
                    l0Bits &= l0Bits - 1ull;
                    if (w >= firstWord && w <= lastWord) flushWord(w);
                }
            }
        } else {
            for (UINT word = firstWord; word <= lastWord; ++word) {
                flushWord(word);
            }
        }
    } catch (...) {
    }
    return flushed;
}

void ScarlettDescriptorBridge::MaterializeRange(Heap& heap, UINT index, UINT count) const
{
    if (count == 0u || index >= heap.LogicalCount()) return;
    const UINT clampedCount = (std::min)(count, heap.LogicalCount() - index);
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap.pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
        (void)MaterializePendingRawRangeLocked(heap, index, clampedCount);
    }
    (void)FlushDirtySlotsInRange(heap, index, clampedCount);
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (heap.lazySrvCount_.load(std::memory_order_acquire) != 0u ||
         heap.lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
        heap.HasAnyMetaBitInRange(index, clampedCount)) {
        (void)UpgradeMaterializedLazySlotsInRange(heap, index, clampedCount);
    }
}

void ScarlettDescriptorBridge::Unregister(Heap* heap)
{
    std::unique_lock lock(mutex_);
    if (heap && heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        heap->visible_ && heap->NativeVisibleHeap() != nullptr) {
        UnregisterVisibleViewHeap(heap->NativeVisibleHeap());
    }
    if (heap && heap->shaderVisibleDirtyCounter_ != nullptr) {
        if (const uint64_t rem = heap->directVisiblePendingRawDirtyCount_.exchange(0ull, std::memory_order_acq_rel)) {
            heap->shaderVisibleDirtyCounter_->fetch_sub(rem, std::memory_order_release);
        }
        heap->shaderVisibleDirtyCounter_ = nullptr;
        heap->visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
        // Invalidate observations retaining the detached work state.
        heap->visibleWorkEpochs_->bindless.structureEpoch.store(0ull, std::memory_order_release);
    }
    if (heap && heap->shaderVisibleDirectDirtyCounter_ != nullptr) {
        if (const uint64_t rem = heap->directVisibleDirtyCount_.exchange(0ull, std::memory_order_acq_rel)) {
            heap->shaderVisibleDirectDirtyCounter_->fetch_sub(rem, std::memory_order_release);
        }
        heap->shaderVisibleDirectDirtyCounter_ = nullptr;
    }
    if (heap && heap->shaderVisibleVaRebindCounter_ != nullptr) {
        std::unique_lock rebindLock(heap->vaRebindDirtyMutex_);
        if (const uint64_t rem = static_cast<uint64_t>(heap->vaRebindDirtySlots_.size())) {
            heap->vaRebindDirtySlots_.clear();
            heap->vaRebindDirtyBits_.clear();
            heap->vaRebindDirtyCount_.store(0u, std::memory_order_release);
            heap->shaderVisibleVaRebindCounter_->fetch_sub(rem, std::memory_order_release);
        }
        heap->shaderVisibleVaRebindCounter_ = nullptr;
    }
    if (heap && heap->shaderVisibleDeferredTexCounter_ != nullptr) {
        if (const uint64_t rem = heap->deferredTexPendingCount_.exchange(0ull, std::memory_order_acq_rel)) {
            heap->shaderVisibleDeferredTexCounter_->fetch_sub(rem, std::memory_order_release);
        }
        heap->shaderVisibleDeferredTexCounter_ = nullptr;
    }
    if (heap && heap->shaderVisibleDeferredTexNoAccessCounter_ != nullptr) {
        if (const uint64_t rem = heap->deferredTexNoAccessCount_.exchange(0ull, std::memory_order_acq_rel)) {
            heap->shaderVisibleDeferredTexNoAccessCounter_->fetch_sub(rem, std::memory_order_release);
        }
        heap->shaderVisibleDeferredTexNoAccessCounter_ = nullptr;
    }
    if (heap && (heap->bridgeUavShadowCounter_ != nullptr ||
                 heap->bridgeRawTwinShadowEpoch_ != nullptr ||
                 heap->shaderVisibleLazyCounter_ != nullptr)) {
        std::unique_lock heapLock(heap->heapMutex_);
        if (heap->bridgeRawTwinShadowEpoch_ != nullptr && !heap->rawTwinShadowSlots_.empty()) {
            heap->bridgeRawTwinShadowEpoch_->fetch_add(1ull, std::memory_order_release);
        }
        heap->bridgeRawTwinShadowEpoch_ = nullptr;
        if (heap->bridgeUavShadowCounter_ != nullptr) {
            if (const uint32_t rem = heap->uavShadowCount_.exchange(0u, std::memory_order_acq_rel)) {
                heap->bridgeUavShadowCounter_->fetch_sub(static_cast<int64_t>(rem), std::memory_order_release);
            }
            heap->bridgeUavShadowCounter_ = nullptr;
        }
        if (heap->shaderVisibleLazyCounter_ != nullptr) {
            const int64_t rem =
                static_cast<int64_t>(heap->lazySrvCount_.exchange(0u, std::memory_order_acq_rel)) +
                static_cast<int64_t>(heap->lazyUavCount_.exchange(0u, std::memory_order_acq_rel));
            if (rem != 0) {
                heap->shaderVisibleLazyCounter_->fetch_sub(rem, std::memory_order_release);
            }
            heap->shaderVisibleLazyCounter_ = nullptr;
        }
    }
    if (heap && heap->viewStripes_) {
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = heap->viewStripes_[s];
            std::lock_guard viewLock(stripe.mutex);
            for (const auto& kv : stripe.views) if (kv.second) UnindexNativeViewLocked(heap, kv.first, *kv.second);
        }
    }
    std::erase(heaps_, heap);
    if (heap && ValidType(heap->type_)) std::erase(heapsByType_[static_cast<size_t>(heap->type_)], heap);
    descriptor_bridge_detail::NoteHeapChanged();
}

auto ScarlettDescriptorBridge::FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count) const -> Span
{
    if (!ValidType(type)) return {};
    struct TlCpuHeapCacheEntry {
        const ScarlettDescriptorBridge* owner = nullptr;
        uint64_t generation = 0ull;
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        Heap* heap = nullptr;
    };
    static constexpr size_t kTlCpuHeapCacheSize = 4u;
    static thread_local std::array<TlCpuHeapCacheEntry, kTlCpuHeapCacheSize> tlCache{};
    const uint64_t gen = descriptor_bridge_detail::HeapGeneration();
    for (size_t i = 0u; i < kTlCpuHeapCacheSize; ++i) {
        const auto& entry = tlCache[i];
        if (entry.generation != gen || entry.owner != this || entry.type != type || !entry.heap) continue;
        for (const auto& range : entry.heap->cpuRanges_) {
            UINT index = 0u;
            if (range.Index(handle, count, index)) {
                Heap* hitHeap = entry.heap;
                if (i > 0u) {
                    const TlCpuHeapCacheEntry promoted = entry;
                    for (size_t j = i; j > 0u; --j) tlCache[j] = tlCache[j - 1u];
                    tlCache[0] = promoted;
                }
                return {hitHeap, index, count};
            }
        }
    }
    for (Heap* heap : heapsByType_[static_cast<size_t>(type)]) {
        for (const auto& range : heap->cpuRanges_) {
            UINT index = 0u;
            if (range.Index(handle, count, index)) {
                for (size_t j = kTlCpuHeapCacheSize - 1u; j > 0u; --j) tlCache[j] = tlCache[j - 1u];
                tlCache[0] = TlCpuHeapCacheEntry{this, gen, type, heap};
                return {heap, index, count};
            }
        }
    }
    return {};
}

bool ScarlettDescriptorBridge::FindRanges(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* starts,
                const UINT* sizes, std::vector<Span>& spans, UINT64& total) const
{
    for (UINT i = 0; i < count; ++i) {
        const UINT size = sizes ? sizes[i] : 1u;
        if (!size) continue;
        const Span span = FindCpu(type, starts[i].ptr, size);
        if (!span.heap) return false;
        spans.push_back(span);
        total += size;
    }
    return true;
}

bool ScarlettDescriptorBridge::Accessible(UINT64 address, UINT64 bytes, bool writable)
{
    while (bytes) {
        MEMORY_BASIC_INFORMATION region{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(static_cast<SIZE_T>(address)), &region, sizeof(region)) ||
            region.State != MEM_COMMIT || (region.Protect & PAGE_GUARD)) return false;
        const DWORD prot = region.Protect & 0xff;
        const bool canWrite = prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                              prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
        if (!canWrite && (writable || (prot != PAGE_READONLY && prot != PAGE_EXECUTE_READ))) return false;
        const UINT64 avail = region.RegionSize - (address - reinterpret_cast<SIZE_T>(region.BaseAddress));
        if (avail >= bytes) return true;
        bytes -= avail;
        address += avail;
    }
    return true;
}

bool ScarlettDescriptorBridge::CanMirror(const Span& span, bool requirePreProbe) noexcept
{
    const Heap& heap = *span.heap;
    if (!heap.mirrorXboxCpu_) return true;
    const UINT64 bytes64 = UINT64{heap.cpuRanges_[0].increment} * span.count;
    if (bytes64 > (std::numeric_limits<SIZE_T>::max)()) return false;
    const SIZE_T bytes = static_cast<SIZE_T>(bytes64);
    const UINT64 destAddr = heap.cpuRanges_[0].At(span.index);
    if (!requirePreProbe && heap.mirrorRangeValidated_ && span.count == 1u &&
        ((destAddr & 4095ull) + bytes <= 4096ull)) return true;
    return descriptor_bridge_detail::SehProbeWritable(destAddr, bytes) &&
        (heap.mirrorRangeValidated_ || descriptor_bridge_detail::SehProbeReadable(heap.CpuAt(span.index).ptr, bytes));
}

void ScarlettDescriptorBridge::ClearNativeViewSlot(Heap& heap, UINT index) const
{
    const uint8_t slotState = heap.initialized_[index].load(std::memory_order_acquire);
    if (!heap.nullDescriptor_.ptr ||
        (slotState != Heap::kSlotStateNative && slotState != Heap::kSlotStateLazyPlaceholder)) return;
    if (index < heap.DirectVisibleCount()) {
        device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(index))},
                                       heap.nullDescriptor_, heap.type_);
        if (heap.HasRawTwinSlot(index)) CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
    }
    device_->CopyDescriptorsSimple(1u, heap.CpuAt(index), heap.nullDescriptor_, heap.type_);
    if (heap.HasRawTwinStaging()) CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
}

void ScarlettDescriptorBridge::ClearInitialized(const Span& span) const
{
    if (!span.heap) return;
    span.heap->BumpTableMutationGen(span.index, span.count);
    const ViewRangeLocks viewLocks(span);
    ClearPendingRawRange(*span.heap, span.index, span.count);
    const bool isSampler = (span.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const bool zeroMirror = cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && span.heap->mirrorXboxCpu_ &&
        (span.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || isSampler) &&
        span.heap->cpuRanges_[0].increment > 0u;
    {
        std::unique_lock<std::mutex> samplerLock;
        if (isSampler) {
            samplerLock = std::unique_lock<std::mutex>(samplerSyncMutex_);
            span.heap->samplerMirrorHash0_.store(0ull, std::memory_order_release);
        }
        if (zeroMirror) {
            const UINT64 bytes64 = UINT64{span.heap->cpuRanges_[0].increment} * span.count;
            if (bytes64 <= (std::numeric_limits<SIZE_T>::max)()) {
                (void)descriptor_bridge_detail::SehZeroMemory(
                    reinterpret_cast<void*>(static_cast<SIZE_T>(span.heap->cpuRanges_[0].At(span.index))),
                    static_cast<SIZE_T>(bytes64));
            }
        }
        for (UINT i = 0; i < span.count; ++i) {
            const UINT index = span.index + i;
            if (span.heap->viewStripes_) {
                std::shared_ptr<const NativeView> removedView;
                {
                    std::lock_guard viewLock(span.heap->ViewStripe(index).mutex);
                    ClearNativeViewSlot(*span.heap, index);
                    removedView = ResetNativeViewLocked(*span.heap, index);
                    span.heap->SetEncodedStride(index, 0u);
                    span.heap->StoreLastSyncedTokenSig(index, 0ull);
                }
                removedView.reset();
            } else {
                ClearNativeViewSlot(*span.heap, index);
                span.heap->StoreLastSyncedTokenSig(index, 0ull);
            }
            span.heap->ClearDirectCbvSlotBound(index);
            span.heap->ClearDeferredTexPending(index);
            span.heap->initialized_[index].store(0u, std::memory_order_release);
            span.heap->InvalidateWriteMemo(index);
        }
    }
    const bool hasClear = !span.heap->clearViews_.empty();
    const bool hasMeta = span.heap->HasAnyMetaBitInRange(span.index, span.count);
    if (hasClear || hasMeta) {
        std::unique_lock heapLock(span.heap->heapMutex_);
        if (hasClear) std::fill_n(span.heap->clearViews_.begin() + span.index, span.count, ClearMetadata{});
        if (hasMeta) {
            bool erasedShadow = false, erasedLazyUav = false, erasedLazySrv = false;
            for (UINT i = 0; i < span.count; ++i) {
                const UINT slotIdx = span.index + i;
                if (!span.heap->HasMetaBit(slotIdx)) continue;
                erasedShadow |= span.heap->EraseUavShadowLocked(slotIdx);
                erasedLazyUav |= (!span.heap->lazyUavSlots_.empty() && span.heap->lazyUavSlots_.erase(slotIdx) != 0u);
                erasedLazySrv |= (!span.heap->lazySrvSlots_.empty() && span.heap->lazySrvSlots_.erase(slotIdx) != 0u);
                span.heap->ClearMetaBit(slotIdx);
            }
            if (erasedShadow) span.heap->SyncUavShadowCountLocked();
            if (erasedLazyUav || erasedLazySrv) span.heap->SyncLazySlotCountsLocked(false);
        }
    }
}

void ScarlettDescriptorBridge::InitializeEmptyDesktopSlot(Heap& heap, UINT index) const
{
    const D3D12_CPU_DESCRIPTOR_HANDLE stagingSlot = heap.CpuAt(index);
    if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        device_->CreateConstantBufferView(nullptr, stagingSlot);
    } else if (heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        const auto defaultSampler = DefaultSampler();
        device_->CreateSampler(&defaultSampler, stagingSlot);
    }
    if (index < heap.DirectVisibleCount()) {
        device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(index))}, stagingSlot, heap.type_);
        if (heap.HasRawTwinSlot(index)) CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(index));
    }
    if (heap.HasRawTwinStaging()) CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(index));
}

bool ScarlettDescriptorBridge::WriteFallbackSlot(Heap& destHeap, UINT destIndex, UINT64 rawSourceAddr, UINT rawStride) const
{
    const Span slot{&destHeap, destIndex, 1u};
    const ViewRangeLocks viewLocks(slot);
    ClearInitialized(slot);
    InitializeEmptyDesktopSlot(destHeap, destIndex);
    if (destHeap.mirrorXboxCpu_) {
        const auto& alias = destHeap.cpuRanges_[0];
        auto* aliasSlot = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(destIndex)));
        const bool ok = rawSourceAddr
            ? descriptor_bridge_detail::SehMoveMemory(
                aliasSlot, reinterpret_cast<const void*>(static_cast<SIZE_T>(rawSourceAddr)), (std::min)(rawStride, alias.increment))
            : descriptor_bridge_detail::SehZeroMemory(aliasSlot, alias.increment);
        if (!ok) return false;
    }
    destHeap.initialized_[destIndex].store(Heap::kSlotStateNative, std::memory_order_release);
    return true;
}

HRESULT ScarlettDescriptorBridge::PrepareCopySource(const Span& source, bool allowRawMirrorCopy) const
{
    Heap& heap = *source.heap;
    const auto type = heap.type_;
    const bool sampler = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    const auto& mirror = heap.cpuRanges_[0];
    if (!allowRawMirrorCopy || !CpuCopyMirrorEnabled() || !heap.mirrorXboxCpu_ ||
        (!sampler && type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) ||
        mirror.increment < (sampler ? sizeof(SamplerMirrorToken) : sizeof(CpuMirrorToken))) {
        return Initialized(heap, source.index, source.count) ? S_OK : E_NOTIMPL;
    }

    // Token bytes are authoritative even when the source slot was already
    // initialized. Copying its old staging descriptor while marking the new
    // token as synchronized would make subsequent binds reuse stale data.
    auto* const signatures = heap.EnsureLastSyncedTokenSigs();
    if (!signatures) return E_OUTOFMEMORY;
    for (UINT slot = source.index; slot < source.index + source.count; ++slot) {
        const uint64_t current = signatures[slot].load(std::memory_order_acquire);
        const uint8_t state = heap.initialized_[slot].load(std::memory_order_acquire);
        const bool initialized = state != Heap::kSlotStateUninitialized;
        const auto* bytes = reinterpret_cast<const void*>(static_cast<SIZE_T>(mirror.At(slot)));

        if (sampler) {
            SamplerMirrorToken token{};
            if (!descriptor_bridge_detail::SehCopyMemory(&token, bytes, sizeof(token))) return E_ACCESSDENIED;
            if (token.magic == kSamplerMirrorTokenMagic) {
                if (initialized && ComputeSamplerMirrorTokenSig(token) == current) continue;
                heap.BumpTableMutationGen(slot);
                bool complete = false;
                SyncDirectMirroredSamplerRange(heap, slot, 1u, &complete, true);
                if (!complete || signatures[slot].load(std::memory_order_acquire) !=
                                     ComputeSamplerMirrorTokenSig(token)) return E_INVALIDARG;
                continue;
            }
            if (initialized && current == 0ull) continue;
            const SamplerMirrorToken empty{};
            if (std::memcmp(&token, &empty, sizeof(token)) != 0) return E_INVALIDARG;
        } else {
            CpuMirrorToken token{};
            if (!descriptor_bridge_detail::SehCopyMemory(&token, bytes, sizeof(token))) return E_ACCESSDENIED;
            if (token.magic == kCpuMirrorTokenMagic) {
                const uint64_t expected = ComputeCpuMirrorTokenSig(token);
                if (initialized && state != Heap::kSlotStatePendingRaw &&
                    IsTokenSigMatched(token, expected, current)) continue;
                if (!IsPendingRawToken(token) && !IsCpuMirrorTokenLive(token)) return E_INVALIDARG;
                heap.BumpTableMutationGen(slot);
                (void)SyncDirectMirroredSlot(heap, slot, token, 0ull, 0ull, true);
                if (!Initialized(heap, slot, 1u) ||
                    !IsTokenSigMatched(token, expected, signatures[slot].load(std::memory_order_acquire))) {
                    return E_INVALIDARG;
                }
                continue;
            }
            if (initialized && current == 0ull) continue;
            const CpuMirrorToken empty{};
            if (std::memcmp(&token, &empty, sizeof(token)) != 0) return E_INVALIDARG;
        }

        // A zeroed title descriptor carries no native view. Initialize native
        // staging with the existing per-type empty descriptor.
        if (!WriteFallbackSlot(heap, slot, 0ull, 0u)) return E_ACCESSDENIED;
    }
    return S_OK;
}

HRESULT ScarlettDescriptorBridge::CopySimple(UINT count, SIZE_T dest, SIZE_T source, D3D12_DESCRIPTOR_HEAP_TYPE type,
                   bool privateCopy, bool allowRawMirrorCopy)
{
    if (!ValidType(type)) return E_INVALIDARG;
    if (!count) return S_OK;
    BridgeSharedLockGuard lock(*this);
    const Span to = FindCpu(type, dest, count);
    const Span from = FindCpu(type, source, count);
    if (!to.heap || !from.heap || Overlaps(to, from) || to.heap->nodeMask_ != from.heap->nodeMask_) return E_INVALIDARG;
    if (!CanMirror(to)) return E_ACCESSDENIED;
    if (const HRESULT hr = PrepareCopySource(from, allowRawMirrorCopy); FAILED(hr)) {
        if (privateCopy && hr == E_NOTIMPL) ClearInitialized(to);
        return hr;
    }
    return Copy(to, from) ? S_OK : E_ACCESSDENIED;
}

void ScarlettDescriptorBridge::CopyHeapMetadata(const Span& dest, const Span& source)
{
    const bool copyClear = !dest.heap->clearViews_.empty();
    const bool srcHasMeta = source.heap->HasAnyMetaBitInRange(source.index, source.count);
    const bool dstHasMeta = dest.heap->HasAnyMetaBitInRange(dest.index, dest.count);
    if (!copyClear && !srcHasMeta && !dstHasMeta) return;
    auto doCopy = [&]() {
        if (copyClear) {
            std::copy_n(source.heap->clearViews_.begin() + source.index, source.count,
                        dest.heap->clearViews_.begin() + dest.index);
            if (source.heap->clearViewCount_.load(std::memory_order_acquire) != 0u) {
                dest.heap->clearViewCount_.store(1u, std::memory_order_release);
            }
        }
        if (!(srcHasMeta || dstHasMeta)) return;
        const bool checkUav = !source.heap->uavShadowSlots_.empty() || !dest.heap->uavShadowSlots_.empty() ||
                              !source.heap->rawTwinShadowSlots_.empty() || !dest.heap->rawTwinShadowSlots_.empty();
        const bool checkLazyUav = !source.heap->lazyUavSlots_.empty() || !dest.heap->lazyUavSlots_.empty();
        const bool checkLazySrv = !source.heap->lazySrvSlots_.empty() || !dest.heap->lazySrvSlots_.empty();
        bool uavModified = false, lazyUavModified = false, lazySrvModified = false;
        auto copySlotMap = [](auto& srcMap, auto& dstMap, UINT srcIdx, UINT dstIdx,
                              bool sBit, bool dBit, bool& dstHasMetaOut, bool& modifiedOut) {
            if (sBit) {
                if (const auto it = srcMap.find(srcIdx); it != srcMap.end()) {
                    auto value = it->second;
                    dstMap[dstIdx] = std::move(value);
                    dstHasMetaOut = true;
                    modifiedOut = true;
                    return;
                }
            }
            if (dBit && !dstMap.empty() && dstMap.erase(dstIdx) != 0u) modifiedOut = true;
        };
        for (UINT i = 0; i < dest.count; ++i) {
            const UINT srcIdx = source.index + i, dstIdx = dest.index + i;
            const bool sBit = source.heap->HasMetaBit(srcIdx), dBit = dest.heap->HasMetaBit(dstIdx);
            if (!sBit && !dBit) continue;
            // Keep any partially copied metadata discoverable if allocation
            // fails and the caller invalidates the destination range.
            if (sBit) dest.heap->SetMetaBit(dstIdx);
            bool dstNowHasMeta = false;
            if (checkUav) {
                if (sBit) {
                    bool srcHadPrimary = false;
                    if (const auto it = source.heap->uavShadowSlots_.find(srcIdx); it != source.heap->uavShadowSlots_.end()) {
                        auto value = it->second;
                        dest.heap->SetUavShadowLocked(dstIdx, std::move(value));
                        srcHadPrimary = true;
                        dstNowHasMeta = true;
                        uavModified = true;
                    }
                    bool srcHadRawTwin = false;
                    if (const auto rawIt = source.heap->rawTwinShadowSlots_.find(srcIdx); rawIt != source.heap->rawTwinShadowSlots_.end()) {
                        auto value = rawIt->second;
                        dest.heap->SetRawTwinShadowLocked(dstIdx, std::move(value));
                        srcHadRawTwin = true;
                        dstNowHasMeta = true;
                        uavModified = true;
                    }
                    if (!srcHadPrimary && dBit && !dest.heap->uavShadowSlots_.empty()) {
                        if (const auto dit = dest.heap->uavShadowSlots_.find(dstIdx); dit != dest.heap->uavShadowSlots_.end()) {
                            dest.heap->RetireUavShadowLocked(std::move(dit->second.shadowResource));
                            if (dest.heap->IsBindlessReadOnlyShadow(dit->second)) {
                                dest.heap->BumpBindlessDirectBufferEpoch(dstIdx);
                            }
                            dest.heap->uavShadowSlots_.erase(dit);
                            uavModified = true;
                        }
                    }
                    if (!srcHadRawTwin && dBit && dest.heap->EraseRawTwinShadowLocked(dstIdx)) {
                        uavModified = true;
                    }
                } else if (dBit && dest.heap->EraseUavShadowLocked(dstIdx)) {
                    uavModified = true;
                }
            }
            if (checkLazyUav) {
                copySlotMap(source.heap->lazyUavSlots_, dest.heap->lazyUavSlots_, srcIdx, dstIdx,
                            sBit, dBit, dstNowHasMeta, lazyUavModified);
            }
            if (checkLazySrv) {
                copySlotMap(source.heap->lazySrvSlots_, dest.heap->lazySrvSlots_, srcIdx, dstIdx,
                            sBit, dBit, dstNowHasMeta, lazySrvModified);
            }
            if (dstNowHasMeta) dest.heap->SetMetaBit(dstIdx);
            else dest.heap->ClearMetaBit(dstIdx);
        }
        if (uavModified) dest.heap->SyncUavShadowCountLocked();
        if (lazyUavModified || lazySrvModified) {
            dest.heap->SyncLazySlotCountsLocked(dest.index < dest.heap->DirectVisibleCount());
        }
    };
    if (dest.heap == source.heap) {
        std::unique_lock lock(dest.heap->heapMutex_);
        doCopy();
    } else {
        const bool destFirst = std::less<Heap*>{}(dest.heap, source.heap);
        Heap* first = destFirst ? dest.heap : source.heap;
        Heap* second = destFirst ? source.heap : dest.heap;
        std::unique_lock lockFirst(first->heapMutex_);
        std::unique_lock lockSecond(second->heapMutex_);
        doCopy();
    }
}

bool ScarlettDescriptorBridge::Copy(const Span& dest, const Span& source)
{
    if (dest.heap) dest.heap->BumpTableMutationGen(dest.index, dest.count);
    const bool isSampler = (dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const bool preserveMirrorTokens = cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        (dest.heap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || isSampler) &&
        dest.heap->mirrorXboxCpu_ && source.heap->mirrorXboxCpu_ &&
        dest.heap->cpuRanges_[0].increment == source.heap->cpuRanges_[0].increment;
    for (UINT attempt = 0u; attempt < 3u; ++attempt) {
        // Pending materialization can wait for a native commit. Its writer needs
        // the source stripe, so materialize before taking either range lock.
        MaterializeRange(*source.heap, source.index, source.count);
        const ViewRangeLocks viewLocks(dest, source);
        if (source.heap->viewStripes_) {
            if (HasUnpublishedNativeSlots(source)) continue;
            if (!Initialized(*source.heap, source.index, source.count)) return false;
        }
        const auto invalidateFailedCopy = [&]() {
            if (!dest.heap->viewStripes_) return;
            ClearInitialized(dest);
            for (UINT i = 0u; i < dest.count; ++i) InitializeEmptyDesktopSlot(*dest.heap, dest.index + i);
        };
        ClearPendingRawRange(*dest.heap, dest.index, dest.count);
        std::unique_lock<std::mutex> samplerLock;
        if (isSampler) {
            samplerLock = std::unique_lock<std::mutex>(samplerSyncMutex_);
            if (preserveMirrorTokens && dest.index < dest.heap->DirectVisibleCount()) {
                (void)dest.heap->EnsureLastSyncedTokenSigs();
            }
        }
        device_->CopyDescriptorsSimple(dest.count, dest.heap->CpuAt(dest.index),
                                       source.heap->CpuAt(source.index), dest.heap->type_);
        if (dest.heap->HasRawTwinStaging()) {
            if (source.heap->HasRawTwinStaging()) {
                device_->CopyDescriptorsSimple(dest.count, dest.heap->RawTwinStagingCpuAt(dest.index),
                                               source.heap->RawTwinStagingCpuAt(source.index), dest.heap->type_);
            } else {
                CopyNullRawTwinRange(*dest.heap, dest.heap->RawTwinStagingCpuAt(dest.index), dest.count);
            }
        }
        const void* rawSrc = preserveMirrorTokens
            ? reinterpret_cast<const void*>(static_cast<SIZE_T>(source.heap->cpuRanges_[0].At(source.index))) : nullptr;
        if (!Publish(dest, nullptr, false, rawSrc, preserveMirrorTokens && source.heap->mirrorRangeValidated_)) {
            invalidateFailedCopy();
            return false;
        }
        if (samplerLock.owns_lock()) samplerLock.unlock();
        if (dest.heap->viewStripes_) {
            for (UINT i = 0u; i < dest.count; ++i) dest.heap->InvalidateWriteMemo(dest.index + i);
        }
        try {
            CopyHeapMetadata(dest, source);
            CopyViewMetadata(dest, source);
        } catch (const std::bad_alloc&) {
            invalidateFailedCopy();
            return false;
        }
        return true;
    }
    return false;
}

HRESULT ScarlettDescriptorBridge::WriteUavWithShadow(D3D12_CPU_DESCRIPTOR_HANDLE dest, UavShadowEntry shadowEntry,
                           ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                           UINT encodedStrideOverride)
{
    BridgeSharedLockGuard lock(*this);
    const Span span = FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, dest.ptr, 1);
    if (!span.heap) {
        if (!IsLooseWritableMirrorDestLocked(dest.ptr)) return E_INVALIDARG;
        const UINT encodedStride = (encodedStrideOverride != 0u) ? encodedStrideOverride : ViewStride(desc);
        CpuMirrorToken mirrorTok{};
        if (!InternUavMirrorToken(
                shadowEntry.shadowResource.Get(), counter, desc, encodedStride, mirrorTok, &shadowEntry,
                false, 0ull, 0ull, 0ull, true, shadowEntry.projection.titleVa)) {
            return E_OUTOFMEMORY;
        }
        if (!descriptor_bridge_detail::SehCopyMemory(
                reinterpret_cast<void*>(dest.ptr), &mirrorTok, sizeof(mirrorTok))) {
            return E_INVALIDARG;
        }
        if (PhaseProfileRuntimeEnabled()) {
            cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
        }
        return S_OK;
    }
    if (!CanMirror(span)) return E_ACCESSDENIED;
    const UINT encodedStride = (encodedStrideOverride != 0u) ? encodedStrideOverride : ViewStride(desc);
    std::shared_ptr<const NativeView> displacedView;
    std::lock_guard viewLock(span.heap->ViewStripe(span.index).mutex);
    ClearPendingRawSlot(*span.heap, span.index);
    std::unique_lock heapLock(span.heap->heapMutex_);
    return PublishShadowUavSlotLocked(
        span, std::move(shadowEntry), counter, desc, encodedStride, /*retryLazy=*/false, displacedView);
}

HRESULT ScarlettDescriptorBridge::PublishShadowUavSlotLocked(
    const Span& span, UavShadowEntry shadow, ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, UINT encodedStride,
    bool retryLazy, std::shared_ptr<const NativeView>& displacedView) const noexcept
{
    if (!shadow.shadowResource) return E_INVALIDARG;
    // Only table bindings run the paired shadow pre-sync and writeback.
    if (stride_layout::IsTextureUav(encodedStride)) encodedStride = 0u;
    auto& heap = *span.heap;
    const UINT slot = span.index;
    std::shared_ptr<NativeView> view;
    try {
        view = std::make_shared<NativeView>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    view->resource = shadow.shadowResource;
    view->counter = counter;
    view->unordered = true;
    view->projection = shadow.projection;
    if (desc) view->uav = *desc;
    SetNativeViewShadowSource(*view, shadow);

    UavShadowEntry rawTwinShadow{};
    if (heap.HasRawTwinStaging()) {
        WriteRawTwinUavToHandles(
            heap, view->resource.Get(), desc, heap.RawTwinStagingCpuAt(slot), {}, nullptr, &rawTwinShadow);
    }

    const auto clearLazyViews = [&] {
        const bool erasedUav = heap.lazyUavSlots_.erase(slot) != 0u;
        const bool erasedSrv = heap.lazySrvSlots_.erase(slot) != 0u;
        if (erasedUav || erasedSrv) {
            heap.SyncLazySlotCountsLocked(false);
        }
    };
    const auto invalidate = [&] {
        // RAW staging may already have been replaced. Leave both banks empty
        // if we cannot publish a matching set of descriptors and slot records.
        const auto nullDesc = MakeNullUavDesc(view->resource->GetDesc(), desc);
        device_->CreateUnorderedAccessView(nullptr, nullptr, &nullDesc, heap.CpuAt(slot));
        if (slot < heap.DirectVisibleCount()) {
            device_->CopyDescriptorsSimple(1u, {static_cast<SIZE_T>(heap.cpuRanges_[2].At(slot))},
                                           heap.CpuAt(slot), heap.type_);
            CopyNullRawTwinToHandle(heap, heap.RawTwinVisibleCpuAt(slot));
        }
        CopyNullRawTwinToHandle(heap, heap.RawTwinStagingCpuAt(slot));
        (void)ResetNativeViewLocked(heap, slot);
        if (heap.EraseUavShadowLocked(slot)) heap.SyncUavShadowCountLocked();
        if (!retryLazy) {
            clearLazyViews();
            heap.ClearMetaBit(slot);
            heap.StoreLastSyncedTokenSig(slot, 0ull);
        }
        heap.ClearDirectCbvSlotBound(slot);
        heap.SetEncodedStride(slot, 0u);
        heap.InvalidateWriteMemo(slot);
        heap.initialized_[slot].store(retryLazy ? Heap::kSlotStateLazyPlaceholder : Heap::kSlotStateUninitialized,
                                     std::memory_order_release);
    };

    CpuMirrorToken mirrorTok{};
    const bool useMirror = cpuCopyMirrorEnabled_.load(std::memory_order_acquire) && heap.mirrorXboxCpu_;
    const bool hasTok = useMirror && InternUavMirrorToken(
        view->resource.Get(), counter, desc, encodedStride, mirrorTok, &shadow,
        false, 0ull, 0ull, 0ull, true, shadow.projection.titleVa);
    try {
        // Keep RAW shadow backing separate from the ordinary UAV and its
        // counter. Complete all fallible metadata updates before visible copy.
        heap.SetUavShadowLocked(slot, std::move(shadow));
        if (rawTwinShadow.shadowResource) {
            heap.SetRawTwinShadowLocked(slot, std::move(rawTwinShadow));
        } else if (heap.EraseRawTwinShadowLocked(slot)) {
            heap.SyncUavShadowCountLocked();
        }
        displacedView = StoreNativeViewLocked(heap, slot, view);
    } catch (const std::bad_alloc&) {
        invalidate();
        return E_OUTOFMEMORY;
    }
    heap.SetMetaBit(slot);
    heap.SetEncodedStride(slot, encodedStride);
    heap.SetDirty(slot, false);
    heap.slotQuickKeys_[slot].store(1ull, std::memory_order_release);
    heap.InvalidateWriteMemo(slot);
    device_->CreateUnorderedAccessView(view->resource.Get(), counter, desc, heap.CpuAt(slot));
    if (!Publish(span, hasTok ? &mirrorTok : nullptr, useMirror && !hasTok)) {
        invalidate();
        return E_ACCESSDENIED;
    }
    clearLazyViews();
    return S_OK;
}

} // namespace pc_compat
