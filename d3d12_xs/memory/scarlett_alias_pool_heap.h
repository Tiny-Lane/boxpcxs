#pragma once

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_proxy.h"
#include "../../xmem/xmem_region_metadata.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

// Physical-PFN-aware placed resource heap packer for Xbox Scarlett GPU-owned
// alias-pool reservations (XMemVirtualAlloc 0x2040_2000, 0x23, 0x2404).
//
// Design invariants:
// 1. Includes ALL CreateResourceFromAddressX members inside the alias-pool
//    reservation: RT/DS textures, non-RT/DS textures, and pass-lifetime buffers
//    (no 512 KiB floor, no 704 MiB cap).
// 2. Layouts are scoped strictly by (regionBase, regionSize, placementGen).
//    On first materialization in a reservation/placementGen, queries mapped PFNs
//    once via XMemCompatQueryPhysicalLayoutBatch, builds shares[i][j] (true iff
//    VA-disjoint and sharing >= 1 live 4 KiB PFN), and packs largest-first at
//    the lowest aligned endpoint where every overlapping placed member shares a
//    physical page. Uses 1 DEFAULT heap on Tier 2 or 3 heaps on Tier 1
//    (RT/DS textures, non-RT/DS textures, buffers).
// 3. Unrelated global XMem mappingGen bumps from texture/geometry streaming do
//    not revalidate or evict planned slots (O(1) hot consumption).
// 4. Late-registered candidates in an already-laid-out reservation pack
//    incrementally into the existing heap (0 extra VRAM) or fall back to
//    standalone committed without creating a duplicate overlapping heap.
// 5. Pool resets (new reservation range, explicit NotifyPoolReset, or detected
//    PFN remap of the pool's own pages) bump placementGen and drop obsolete
//    layouts from layouts_; each placed resource holds its parent ID3D12Heap
//    via SetPrivateDataInterface(kParentHeapGuid), so old heaps retire cleanly
//    the instant their last placed resource is destroyed.
class ScarlettAliasPoolHeap final : public std::enable_shared_from_this<ScarlettAliasPoolHeap> {
public:
    using PhysicalLayoutBatchFn = BOOL(WINAPI*)(
        const XMemCompatPhysicalAliasQuery* queries,
        UINT32 queryCount,
        XMemCompatPhysicalLayoutSpan* outSpans,
        UINT32 maxSpans,
        XMemCompatPhysicalAliasSlice* outSlices,
        UINT32* requiredCount,
        UINT64* outMappingGen);
    using StableMappingGenFn = BOOL(WINAPI*)(UINT64* outGeneration);

    struct BudgetHooks {
        // When false (e.g. card budget >= 10 GiB or PC_COMPAT_ALIAS_SHARE=0),
        // TryAcquirePlacement returns false so each resource uses its own memory.
        bool allowShare = true;
        // Optional callback invoked for each newly created ID3D12Heap (e.g. to
        // tag PhysicalMemoryPool::AliasPool via ScarlettVramBudget::TagWholeHeap).
        HRESULT (*onHeapCreated)(void* ctx, ID3D12Heap* heap) noexcept = nullptr;
        void* ctx = nullptr;
    };

    struct Stats {
        UINT64 layoutsBuilt = 0ull;
        UINT64 placedCount = 0ull;
        UINT64 placedTextures = 0ull;
        UINT64 placedBuffers = 0ull;
        UINT64 latePlacedCount = 0ull;
        UINT64 lateFallbackCount = 0ull;
        UINT64 sameVaRejectedCount = 0ull;
        UINT64 unlikeCount = 0ull;
        UINT64 busyCount = 0ull;
        UINT64 noHeapCount = 0ull;
        UINT64 refusedCount = 0ull;
        UINT64 poolResets = 0ull;
        UINT64 liveMemberCount = 0ull;
        UINT64 liveHeapCount = 0ull;
        UINT64 liveHeapBytes = 0ull;
        UINT64 lastLayoutMembers = 0ull;
        UINT64 lastLayoutOwnBytes = 0ull;
        UINT64 lastLayoutHeapBytes = 0ull;
        UINT64 cumulativeOwnBytes = 0ull;
        UINT64 cumulativeHeapBytes = 0ull;
        UINT64 currentPlacementGen = 0ull;
        UINT64 placedRtDsTextures = 0ull;
        UINT64 placedNonRtTextures = 0ull;
        UINT64 retiredHeapCount = 0ull;
        UINT64 retiredHeapBytes = 0ull;
        UINT64 standaloneFallbackCount = 0ull;
        UINT64 standaloneFallbackBytes = 0ull;
        UINT64 lastLayoutTier = 0ull;
    };

    static constexpr GUID kParentHeapGuid = {
        0x8e0b2f64u, 0x6c1du, 0x4e57u,
        {0x9au, 0x33u, 0x51u, 0xd0u, 0xc7u, 0xa4u, 0xe2u, 0xb9u}};

    static constexpr GUID kLiveHeapMetricGuid = {
        0x4c91a73bu, 0x2d08u, 0x4f19u,
        {0x8bu, 0x52u, 0x63u, 0xe1u, 0x90u, 0x47u, 0x1au, 0xd5u}};

    struct PhysicalLayoutProvider {
        PhysicalLayoutBatchFn queryBatch = nullptr;
        StableMappingGenFn tryGetStableMappingGen = nullptr;
    };

    struct Config {
        PhysicalLayoutProvider physicalLayoutProvider{};
        // Optional upper bound on D3D12 resource heap tier (0 = auto-detect from device).
        // Setting D3D12_RESOURCE_HEAP_TIER_1 selects 3-bucket heap segregation (RT/DS,
        // non-RT/DS textures, buffers) regardless of device tier.
        D3D12_RESOURCE_HEAP_TIER maxResourceHeapTier = static_cast<D3D12_RESOURCE_HEAP_TIER>(0);
    };

    ScarlettAliasPoolHeap() noexcept = default;
    explicit ScarlettAliasPoolHeap(const Config& config) noexcept
        : maxResourceHeapTier_(config.maxResourceHeapTier)
        , physicalLayoutProvider_(config.physicalLayoutProvider)
    {
    }
    ~ScarlettAliasPoolHeap() noexcept = default;

    ScarlettAliasPoolHeap(const ScarlettAliasPoolHeap&) = delete;
    ScarlettAliasPoolHeap& operator=(const ScarlettAliasPoolHeap&) = delete;

    // Process-wide primary instance registration (weakly held) so telemetry.txt
    // reports [pc_compat][alias_pool_telemetry] without holding a lifetime cycle.
    static void RegisterPrimaryInstance(const std::shared_ptr<ScarlettAliasPoolHeap>& pool) noexcept
    {
        auto& slot = PrimarySlot();
        std::lock_guard<std::mutex> lock(slot.mutex);
        slot.weak = pool;
    }

    [[nodiscard]] static std::shared_ptr<ScarlettAliasPoolHeap> GetPrimaryInstance() noexcept
    {
        auto& slot = PrimarySlot();
        std::lock_guard<std::mutex> lock(slot.mutex);
        return slot.weak.lock();
    }

    [[nodiscard]] static Stats SnapshotPrimaryStats() noexcept
    {
        if (auto pool = GetPrimaryInstance()) {
            return pool->SnapshotStats();
        }
        return {};
    }

    static void AppendAliasPoolTelemetryLine(std::string& out) noexcept
    {
        const Stats s = SnapshotPrimaryStats();
        constexpr double kInvMiB = 1.0 / (1024.0 * 1024.0);
        char buf[640]{};
        const int n = std::snprintf(
            buf, sizeof(buf),
            "[pc_compat][alias_pool_telemetry] gen=%llu resets=%llu lay=%llu mem=%llu "
            "pl=%llu(tex=%llu buf=%llu) late=%llu/%llu vaRej=%llu unl=%llu busy=%llu noH=%llu ref=%llu "
            "heaps=%llu liveMB=%.1f last(n=%llu ownMB=%.1f heapMB=%.1f) cum(ownMB=%.1f heapMB=%.1f) "
            "rt=%llu nrt=%llu tier=%llu ret=%llu/%.1f fb=%llu/%.1f\n",
            static_cast<unsigned long long>(s.currentPlacementGen),
            static_cast<unsigned long long>(s.poolResets),
            static_cast<unsigned long long>(s.layoutsBuilt),
            static_cast<unsigned long long>(s.liveMemberCount),
            static_cast<unsigned long long>(s.placedCount),
            static_cast<unsigned long long>(s.placedTextures),
            static_cast<unsigned long long>(s.placedBuffers),
            static_cast<unsigned long long>(s.latePlacedCount),
            static_cast<unsigned long long>(s.lateFallbackCount),
            static_cast<unsigned long long>(s.sameVaRejectedCount),
            static_cast<unsigned long long>(s.unlikeCount),
            static_cast<unsigned long long>(s.busyCount),
            static_cast<unsigned long long>(s.noHeapCount),
            static_cast<unsigned long long>(s.refusedCount),
            static_cast<unsigned long long>(s.liveHeapCount),
            static_cast<double>(s.liveHeapBytes) * kInvMiB,
            static_cast<unsigned long long>(s.lastLayoutMembers),
            static_cast<double>(s.lastLayoutOwnBytes) * kInvMiB,
            static_cast<double>(s.lastLayoutHeapBytes) * kInvMiB,
            static_cast<double>(s.cumulativeOwnBytes) * kInvMiB,
            static_cast<double>(s.cumulativeHeapBytes) * kInvMiB,
            static_cast<unsigned long long>(s.placedRtDsTextures),
            static_cast<unsigned long long>(s.placedNonRtTextures),
            static_cast<unsigned long long>(s.lastLayoutTier),
            static_cast<unsigned long long>(s.retiredHeapCount),
            static_cast<double>(s.retiredHeapBytes) * kInvMiB,
            static_cast<unsigned long long>(s.standaloneFallbackCount),
            static_cast<double>(s.standaloneFallbackBytes) * kInvMiB);
        if (n > 0) {
            try {
                const size_t len = (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u);
                out.append(buf, len);
            } catch (...) {
            }
        }
    }

    // Registers any CreateResourceFromAddressX member (RT/DS texture, non-RT/DS
    // texture, or pass-lifetime buffer) inside an alias-pool reservation
    // [regionBase, regionBase + regionSize).
    // Passing a new (regionBase, regionSize) automatically bumps placementGen
    // and drops obsolete layouts (whose heaps retire with their last placed resource).
    [[nodiscard]] uint64_t RegisterCandidate(
        UINT64 regionBase,
        UINT64 regionSize,
        UINT64 titleVa,
        UINT64 spanBytes,
        const D3D12_RESOURCE_DESC& plannedNativeDesc,
        DXGI_FORMAT originalScarlettFormat) noexcept
    {
        if (regionBase == 0ull || regionSize == 0ull ||
            titleVa == 0ull || spanBytes == 0ull ||
            titleVa < regionBase || (titleVa - regionBase) >= regionSize) {
            return 0ull;
        }
        const uint64_t id = nextCandidateId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (activeRegionBase_ == 0ull) {
                activeRegionBase_ = regionBase;
                activeRegionSize_ = regionSize;
            } else if (activeRegionBase_ != regionBase || activeRegionSize_ != regionSize) {
                // One alias pool reservation is live at a time: a new range means
                // the previous reservation was freed. Drop obsolete layouts immediately
                // (live placed resources keep old ID3D12Heaps alive via private data).
                ++placementGen_;
                currentPlacementGen_.store(placementGen_, std::memory_order_release);
                poolResets_.fetch_add(1ull, std::memory_order_relaxed);
                activeRegionBase_ = regionBase;
                activeRegionSize_ = regionSize;
                DropObsoleteLayoutsLocked(regionBase, regionSize, placementGen_, droppedHeaps);
            }
            candidates_.emplace(id, Candidate{
                id, regionBase, regionSize, placementGen_, titleVa, spanBytes,
                plannedNativeDesc, originalScarlettFormat, false});
            liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
        } catch (...) {
            droppedHeaps.clear();
            return 0ull;
        }
        droppedHeaps.clear();
        return id;
    }

    // Removes a cold candidate on proxy destruction. Drops any Layout that has
    // zero remaining unconsumed places, zero live placed resources, and zero pending attaches.
    void UnregisterCandidate(uint64_t candidateId) noexcept
    {
        if (candidateId == 0ull) return;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            candidates_.erase(candidateId);
            liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
            for (auto it = layouts_.begin(); it != layouts_.end();) {
                const bool erasedPlace = (it->places.erase(candidateId) > 0u);
                if (erasedPlace) {
                    const auto mit = it->memberIndexByCandId.find(candidateId);
                    if (mit != it->memberIndexByCandId.end() && mit->second < it->members.size()) {
                        it->members[mit->second].retired = true;
                    }
                }
                if (IsLayoutDrainableLocked(*it)) {
                    CollectHeapsForDrop(*it, droppedHeaps);
                    it = layouts_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        droppedHeaps.clear();
    }

    // Explicitly bumps placementGen and drops obsolete layouts (e.g. on an
    // explicit reservation reset at the same address range). Live placed
    // resources retain their old ID3D12Heap until destroyed.
    uint64_t NotifyPoolReset(UINT64 regionBase = 0ull, UINT64 regionSize = 0ull) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
        uint64_t newGen = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++placementGen_;
            newGen = placementGen_;
            currentPlacementGen_.store(newGen, std::memory_order_release);
            poolResets_.fetch_add(1ull, std::memory_order_relaxed);
            if (regionBase != 0ull && regionSize != 0ull) {
                activeRegionBase_ = regionBase;
                activeRegionSize_ = regionSize;
            }
            DropObsoleteLayoutsLocked(activeRegionBase_, activeRegionSize_, newGen, droppedHeaps);
            for (auto& [id, cand] : candidates_) {
                if (cand.regionBase == activeRegionBase_ && cand.regionSize == activeRegionSize_) {
                    cand.placementGen = newGen;
                    cand.assignedToLayout = false;
                }
            }
        }
        droppedHeaps.clear();
        return newGen;
    }

    // Attempts to acquire a (heap, offset) placement in the reservation's shared
    // PFN-overlap alias heap for a texture OR pass-lifetime buffer.
    // Caller MUST call either AttachPlacedMetadata(placed, outHeap, heapStorageId)
    // on success or RecordRefused(outHeap) on CreatePlacedResource failure.
    [[nodiscard]] bool TryAcquirePlacement(
        ID3D12Device& device,
        uint64_t candidateId,
        const D3D12_RESOURCE_DESC& nativeDesc,
        DXGI_FORMAT originalScarlettFormat,
        const BudgetHooks& budgetHooks,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        uint64_t* outHeapStorageId = nullptr) noexcept
    {
        outHeap.Reset();
        outOffset = 0ull;
        outOwnBytes = 0ull;
        if (outHeapStorageId) *outHeapStorageId = 0ull;
        if (candidateId == 0ull || !budgetHooks.allowShare) {
            return false;
        }

        // Fast path: O(1) hit in an active Layout matching (regionBase, regionSize, placementGen).
        // Never re-queries XMem on unrelated global mappingGen bumps from streaming.
        bool needColdPath = false;
        if (TryConsumePlannedPlace(
                candidateId, nativeDesc, outHeap, outOffset, outOwnBytes, outHeapStorageId, needColdPath)) {
            return true;
        }
        if (!needColdPath) {
            return false;
        }

        // Cold path: serialize layout build, late placement, and pool-remap detection.
        std::lock_guard<std::mutex> buildGuard(layoutBuildMutex_);

        if (TryConsumePlannedPlace(
                candidateId, nativeDesc, outHeap, outOffset, outOwnBytes, outHeapStorageId, needColdPath)) {
            return true;
        }
        if (!needColdPath) {
            return false;
        }

        // If a Layout already exists for this candidate's (regionBase, regionSize, placementGen):
        // either detect a same-range pool PFN remap (which bumps placementGen and drops the old
        // layout so we build a fresh one below), OR pack the late candidate into the existing
        // heap (0 extra VRAM) / fall back to standalone without duplicating the heap.
        bool handledByExistingLayout = false;
        if (TryHandleLateOrRemapCandidate(
                device, candidateId, nativeDesc, originalScarlettFormat,
                outHeap, outOffset, outOwnBytes, outHeapStorageId, handledByExistingLayout)) {
            return true;
        }
        if (handledByExistingLayout) {
            return false;
        }

        return BuildReservationLayoutAndConsume(
            device, candidateId, nativeDesc, originalScarlettFormat, budgetHooks,
            outHeap, outOffset, outOwnBytes, outHeapStorageId);
    }

    // Convenience overload without BudgetHooks (defaults allowShare=true, no heap callback).
    [[nodiscard]] bool TryAcquirePlacement(
        ID3D12Device& device,
        uint64_t candidateId,
        const D3D12_RESOURCE_DESC& nativeDesc,
        DXGI_FORMAT originalScarlettFormat,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        uint64_t* outHeapStorageId = nullptr) noexcept
    {
        return TryAcquirePlacement(
            device, candidateId, nativeDesc, originalScarlettFormat, BudgetHooks{},
            outHeap, outOffset, outOwnBytes, outHeapStorageId);
    }

    // Attaches the parent ID3D12Heap lifetime tag (which keeps the parent heap
    // alive until the placed resource dies and drives zero-leak layout teardown),
    // the aliased-pool marker tag, and AliasBackingTopology::AliasPoolGpuOwned.
    static bool AttachPlacedMetadata(
        ID3D12Resource* placed,
        ID3D12Heap* heap,
        uint64_t physicalStorageId = 0ull,
        uint64_t aliasHeapOffset = 0ull) noexcept
    {
        if (!placed || !heap) return false;
        std::weak_ptr<ScarlettAliasPoolHeap> ownerWeak;
        std::shared_ptr<LayoutLifetime> layoutLife;
        uint64_t resolvedStorageId = physicalStorageId;
        {
            IUnknown* raw = nullptr;
            UINT sz = sizeof(raw);
            if (SUCCEEDED(heap->GetPrivateData(kLiveHeapMetricGuid, &sz, &raw)) && raw && sz == sizeof(raw)) {
                Microsoft::WRL::ComPtr<IUnknown> hold;
                hold.Attach(raw);
                auto* const mtag = static_cast<LiveHeapMetricTag*>(raw);
                ownerWeak = mtag->OwnerWeak();
                layoutLife = mtag->LayoutLife();
                if (resolvedStorageId == 0ull) {
                    resolvedStorageId = mtag->HeapStorageId();
                }
            }
        }
        if (!ScarlettResource::MarkNativeAliasedPoolResource(placed)) {
            return false;
        }
        if (resolvedStorageId == 0ull) {
            resolvedStorageId = ScarlettResource::AllocatePhysicalStorageId();
        }
        (void)ScarlettResource::SetNativeAliasBackingTopology(
            placed,
            AliasBackingTopologyInfo{
                AliasBackingTopology::AliasPoolGpuOwned,
                resolvedStorageId,
                1ull,
                aliasHeapOffset});
        Microsoft::WRL::ComPtr<PlacedResourceTag> ptag;
        ptag.Attach(new (std::nothrow) PlacedResourceTag(heap, std::move(ownerWeak), std::move(layoutLife)));
        if (!ptag || FAILED(placed->SetPrivateDataInterface(kParentHeapGuid, ptag.Get()))) {
            return false;
        }
        ptag->Arm();
        return true;
    }

    void RecordRefused(ID3D12Heap* heap = nullptr) noexcept
    {
        refusedCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (!heap) return;
        IUnknown* raw = nullptr;
        UINT sz = sizeof(raw);
        if (SUCCEEDED(heap->GetPrivateData(kLiveHeapMetricGuid, &sz, &raw)) && raw && sz == sizeof(raw)) {
            Microsoft::WRL::ComPtr<IUnknown> hold;
            hold.Attach(raw);
            auto* const mtag = static_cast<LiveHeapMetricTag*>(raw);
            if (auto life = mtag->LayoutLife()) {
                DecrementSat(life->pendingAttachCount);
                if (life->livePlacedCount.load(std::memory_order_acquire) == 0ull &&
                    life->pendingAttachCount.load(std::memory_order_acquire) == 0ull) {
                    OnLayoutPlacedDrained(life->layoutId);
                }
            }
        }
    }

    void RecordStandaloneFallback(UINT64 ownBytes) noexcept
    {
        standaloneFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (ownBytes > 0ull) {
            standaloneFallbackBytes_.fetch_add(ownBytes, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] Stats SnapshotStats() const noexcept
    {
        return Stats{
            layoutsBuilt_.load(std::memory_order_relaxed),
            placedCount_.load(std::memory_order_relaxed),
            placedTextures_.load(std::memory_order_relaxed),
            placedBuffers_.load(std::memory_order_relaxed),
            latePlacedCount_.load(std::memory_order_relaxed),
            lateFallbackCount_.load(std::memory_order_relaxed),
            sameVaRejectedCount_.load(std::memory_order_relaxed),
            unlikeCount_.load(std::memory_order_relaxed),
            busyCount_.load(std::memory_order_relaxed),
            noHeapCount_.load(std::memory_order_relaxed),
            refusedCount_.load(std::memory_order_relaxed),
            poolResets_.load(std::memory_order_relaxed),
            liveMemberCount_.load(std::memory_order_relaxed),
            liveHeapCount_.load(std::memory_order_relaxed),
            liveHeapBytes_.load(std::memory_order_relaxed),
            lastLayoutMembers_.load(std::memory_order_relaxed),
            lastLayoutOwnBytes_.load(std::memory_order_relaxed),
            lastLayoutHeapBytes_.load(std::memory_order_relaxed),
            cumulativeOwnBytes_.load(std::memory_order_relaxed),
            cumulativeHeapBytes_.load(std::memory_order_relaxed),
            currentPlacementGen_.load(std::memory_order_relaxed),
            placedRtDsTextures_.load(std::memory_order_relaxed),
            placedNonRtTextures_.load(std::memory_order_relaxed),
            retiredHeapCount_.load(std::memory_order_relaxed),
            retiredHeapBytes_.load(std::memory_order_relaxed),
            standaloneFallbackCount_.load(std::memory_order_relaxed),
            standaloneFallbackBytes_.load(std::memory_order_relaxed),
            lastLayoutTier_.load(std::memory_order_relaxed),
        };
    }

private:
    static constexpr UINT64 kPlacementGranularity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

    struct PrimaryInstanceSlot {
        std::mutex mutex;
        std::weak_ptr<ScarlettAliasPoolHeap> weak;
    };

    static PrimaryInstanceSlot& PrimarySlot() noexcept
    {
        static auto* s_slot = new PrimaryInstanceSlot();
        return *s_slot;
    }

    struct PfnRun {
        UINT64 firstPfn = 0ull;
        UINT64 endPfn = 0ull; // exclusive
    };

    struct RefusedKey {
        UINT64 regionBase = 0ull;
        UINT64 regionSize = 0ull;
        uint64_t placementGen = 0ull;

        bool operator==(const RefusedKey& o) const noexcept
        {
            return regionBase == o.regionBase && regionSize == o.regionSize &&
                   placementGen == o.placementGen;
        }
    };

    struct LayoutLifetime {
        uint64_t layoutId = 0ull;
        std::atomic<uint64_t> livePlacedCount{0ull};
        std::atomic<uint64_t> pendingAttachCount{0ull};
    };

    struct Candidate {
        uint64_t id = 0ull;
        UINT64 regionBase = 0ull;
        UINT64 regionSize = 0ull;
        uint64_t placementGen = 0ull;
        UINT64 titleVa = 0ull;
        UINT64 spanBytes = 0ull;
        D3D12_RESOURCE_DESC desc{};
        DXGI_FORMAT origScarlettFmt = DXGI_FORMAT_UNKNOWN;
        bool assignedToLayout = false;
    };

    struct Place {
        size_t heapIndex = 0u;
        UINT64 offset = 0ull;
        UINT64 ownBytes = 0ull;
        D3D12_RESOURCE_DESC desc{};
    };

    struct LayoutMember {
        uint64_t candidateId = 0ull;
        XMemCompatPhysicalAliasQuery query{};
        uint64_t pfnSigLo = 0ull;
        uint64_t pfnSigHi = 0ull;
        std::vector<PfnRun> pfnRuns;
        size_t heapIndex = 0u;
        UINT64 from = 0ull;
        UINT64 to = 0ull;
        bool consumed = false;
        bool retired = false;
    };

    struct Layout {
        uint64_t layoutId = 0ull;
        UINT64 regionBase = 0ull;
        UINT64 regionSize = 0ull;
        uint64_t placementGen = 0ull;
        UINT64 mappingGen = 0ull;
        bool oneHeap = true;
        std::shared_ptr<LayoutLifetime> lifetime;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> heaps;
        std::vector<uint64_t> heapStorageIds;
        std::vector<UINT64> heapSizes;
        std::vector<UINT64> heapAligns;
        std::vector<std::vector<UINT64>> heapEnds;
        std::vector<PfnRun> unionPfnRuns;
        std::vector<LayoutMember> members;
        std::unordered_map<uint64_t, size_t> memberIndexByCandId;
        std::unordered_map<uint64_t, Place> places;
    };

    static void DecrementSat(std::atomic<uint64_t>& a) noexcept
    {
        uint64_t cur = a.load(std::memory_order_relaxed);
        while (cur > 0ull && !a.compare_exchange_weak(
            cur, cur - 1ull, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
    }

    // Tracks live resident ID3D12Heap count/bytes until final COM destruction.
    class LiveHeapMetricTag final : public IUnknown {
    public:
        LiveHeapMetricTag(
            std::weak_ptr<ScarlettAliasPoolHeap> owner,
            std::shared_ptr<LayoutLifetime> layoutLife,
            UINT64 bytes,
            uint64_t heapStorageId) noexcept
            : owner_(std::move(owner)),
              layoutLife_(std::move(layoutLife)),
              bytes_(bytes),
              heapStorageId_(heapStorageId) {}
        ~LiveHeapMetricTag() noexcept
        {
            if (armed_) {
                if (auto p = owner_.lock()) {
                    p->OnHeapDestroyed(bytes_);
                }
            }
        }
        void Arm() noexcept
        {
            if (auto p = owner_.lock()) {
                p->OnHeapCreated(bytes_);
                armed_ = true;
            }
        }
        [[nodiscard]] const std::weak_ptr<ScarlettAliasPoolHeap>& OwnerWeak() const noexcept { return owner_; }
        [[nodiscard]] const std::shared_ptr<LayoutLifetime>& LayoutLife() const noexcept { return layoutLife_; }
        [[nodiscard]] uint64_t HeapStorageId() const noexcept { return heapStorageId_; }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() noexcept override
        {
            return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        ULONG STDMETHODCALLTYPE Release() noexcept override
        {
            const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (rem == 0u) delete this;
            return rem;
        }
    private:
        std::atomic<ULONG> refs_{1u};
        std::weak_ptr<ScarlettAliasPoolHeap> owner_;
        std::shared_ptr<LayoutLifetime> layoutLife_;
        UINT64 bytes_ = 0ull;
        uint64_t heapStorageId_ = 0ull;
        bool armed_ = false;
    };

    // Attached to every placed ID3D12Resource so its parent ID3D12Heap stays alive
    // until final resource destruction and its Layout drops immediately when drained.
    class PlacedResourceTag final : public IUnknown {
    public:
        PlacedResourceTag(
            ID3D12Heap* heap,
            std::weak_ptr<ScarlettAliasPoolHeap> owner,
            std::shared_ptr<LayoutLifetime> layoutLife) noexcept
            : heap_(heap), owner_(std::move(owner)), layoutLife_(std::move(layoutLife)) {}
        ~PlacedResourceTag() noexcept
        {
            if (armed_ && layoutLife_) {
                const uint64_t prev = layoutLife_->livePlacedCount.fetch_sub(1ull, std::memory_order_acq_rel);
                if (prev == 1ull && layoutLife_->pendingAttachCount.load(std::memory_order_acquire) == 0ull) {
                    if (auto p = owner_.lock()) {
                        p->OnLayoutPlacedDrained(layoutLife_->layoutId);
                    }
                }
            }
        }
        void Arm() noexcept
        {
            if (layoutLife_) {
                layoutLife_->livePlacedCount.fetch_add(1ull, std::memory_order_acq_rel);
                DecrementSat(layoutLife_->pendingAttachCount);
                armed_ = true;
            }
        }
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() noexcept override
        {
            return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        }
        ULONG STDMETHODCALLTYPE Release() noexcept override
        {
            const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
            if (rem == 0u) delete this;
            return rem;
        }
    private:
        std::atomic<ULONG> refs_{1u};
        Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
        std::weak_ptr<ScarlettAliasPoolHeap> owner_;
        std::shared_ptr<LayoutLifetime> layoutLife_;
        bool armed_ = false;
    };

    static bool IsLayoutDrainableLocked(const Layout& l) noexcept
    {
        if (!l.places.empty()) return false;
        if (!l.lifetime) return true;
        return l.lifetime->livePlacedCount.load(std::memory_order_acquire) == 0ull &&
               l.lifetime->pendingAttachCount.load(std::memory_order_acquire) == 0ull;
    }

    static void CollectHeapsForDrop(
        Layout& l, std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>>& droppedHeaps) noexcept
    {
        for (auto& h : l.heaps) {
            if (h) {
                try { droppedHeaps.push_back(std::move(h)); } catch (...) {}
            }
        }
    }

    void DropObsoleteLayoutsLocked(
        UINT64 liveBase,
        UINT64 liveSize,
        uint64_t liveGen,
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>>& droppedHeaps) noexcept
    {
        for (auto it = layouts_.begin(); it != layouts_.end();) {
            if (it->regionBase != liveBase || it->regionSize != liveSize ||
                it->placementGen != liveGen) {
                CollectHeapsForDrop(*it, droppedHeaps);
                it = layouts_.erase(it);
            } else {
                ++it;
            }
        }
        refused_.erase(
            std::remove_if(refused_.begin(), refused_.end(), [&](const RefusedKey& k) noexcept {
                return k.regionBase != liveBase || k.regionSize != liveSize || k.placementGen != liveGen;
            }),
            refused_.end());
    }

    void OnLayoutPlacedDrained(uint64_t layoutId) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = layouts_.begin(); it != layouts_.end(); ++it) {
                if (it->layoutId != layoutId) continue;
                if (IsLayoutDrainableLocked(*it)) {
                    CollectHeapsForDrop(*it, droppedHeaps);
                    layouts_.erase(it);
                }
                break;
            }
        }
        droppedHeaps.clear();
    }

    void OnHeapCreated(UINT64 bytes) noexcept
    {
        liveHeapCount_.fetch_add(1ull, std::memory_order_relaxed);
        liveHeapBytes_.fetch_add(bytes, std::memory_order_acq_rel);
    }

    void OnHeapDestroyed(UINT64 bytes) noexcept
    {
        UINT64 cur = liveHeapCount_.load(std::memory_order_relaxed);
        while (cur > 0ull && !liveHeapCount_.compare_exchange_weak(cur, cur - 1ull, std::memory_order_relaxed)) {}
        UINT64 curB = liveHeapBytes_.load(std::memory_order_relaxed);
        while (!liveHeapBytes_.compare_exchange_weak(
            curB, (curB >= bytes) ? (curB - bytes) : 0ull, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
        retiredHeapCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (bytes > 0ull) {
            retiredHeapBytes_.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void EraseCandidateUnlocked(uint64_t candidateId) noexcept
    {
        if (candidateId == 0ull) return;
        std::lock_guard<std::mutex> lock(mutex_);
        candidates_.erase(candidateId);
        liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
    }

    static constexpr UINT64 AlignUpU64(UINT64 v, UINT64 align) noexcept
    {
        if (align <= 1ull) return v;
        const UINT64 rem = v % align;
        if (rem == 0ull) return v;
        const UINT64 add = align - rem;
        return (v <= UINT64_MAX - add) ? (v + add) : UINT64_MAX;
    }

    static constexpr bool RangesOverlapU64(UINT64 aStart, UINT64 aBytes, UINT64 bStart, UINT64 bBytes) noexcept
    {
        if (aBytes == 0ull || bBytes == 0ull) return false;
        const UINT64 aEnd = (aStart <= UINT64_MAX - aBytes) ? (aStart + aBytes) : UINT64_MAX;
        const UINT64 bEnd = (bStart <= UINT64_MAX - bBytes) ? (bStart + bBytes) : UINT64_MAX;
        return aStart < bEnd && bStart < aEnd;
    }

    static bool SamePlacementDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) noexcept
    {
        return a.Dimension == b.Dimension &&
               a.Width == b.Width &&
               a.Height == b.Height &&
               a.DepthOrArraySize == b.DepthOrArraySize &&
               a.MipLevels == b.MipLevels &&
               a.Format == b.Format &&
               a.SampleDesc.Count == b.SampleDesc.Count &&
               a.SampleDesc.Quality == b.SampleDesc.Quality &&
               a.Layout == b.Layout &&
               a.Flags == b.Flags;
    }

    static bool IsRtOrDsTexture(const D3D12_RESOURCE_DESC& d) noexcept
    {
        return d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
               (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    }

    // Tier-2 uses 1 heap (bucket 0). Tier-1 uses 3 heaps:
    //   0: RT/DS textures, 1: non-RT/DS textures, 2: buffers.
    static size_t HeapBucketForDesc(const D3D12_RESOURCE_DESC& d, bool oneHeap) noexcept
    {
        if (oneHeap) return 0u;
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return 2u;
        return IsRtOrDsTexture(d) ? 0u : 1u;
    }

    static bool IsBetterVaPrimary(const Candidate& a, const Candidate& b) noexcept
    {
        const bool aRtDs = IsRtOrDsTexture(a.desc);
        const bool bRtDs = IsRtOrDsTexture(b.desc);
        if (aRtDs != bRtDs) return aRtDs;
        if (a.spanBytes != b.spanBytes) return a.spanBytes > b.spanBytes;
        return a.id > b.id;
    }

    static void NormalizePfnRuns(std::vector<PfnRun>& runs) noexcept
    {
        if (runs.size() <= 1u) return;
        std::sort(runs.begin(), runs.end(), [](const PfnRun& a, const PfnRun& b) noexcept {
            if (a.firstPfn != b.firstPfn) return a.firstPfn < b.firstPfn;
            return a.endPfn < b.endPfn;
        });
        size_t w = 0u;
        for (size_t i = 0u; i < runs.size(); ++i) {
            if (w == 0u || runs[i].firstPfn > runs[w - 1u].endPfn) {
                runs[w++] = runs[i];
            } else if (runs[i].endPfn > runs[w - 1u].endPfn) {
                runs[w - 1u].endPfn = runs[i].endPfn;
            }
        }
        runs.resize(w);
    }

    static bool HasPfnOverlap(const std::vector<PfnRun>& a, const std::vector<PfnRun>& b) noexcept
    {
        size_t i = 0u, j = 0u;
        while (i < a.size() && j < b.size()) {
            if (a[i].endPfn <= b[j].firstPfn) {
                ++i;
            } else if (b[j].endPfn <= a[i].firstPfn) {
                ++j;
            } else {
                return true;
            }
        }
        return false;
    }

    static void MergePfnRunsInto(std::vector<PfnRun>& dst, const std::vector<PfnRun>& src)
    {
        if (src.empty()) return;
        dst.insert(dst.end(), src.begin(), src.end());
        NormalizePfnRuns(dst);
    }

    static constexpr UINT64 kPfnPageBytes = 4096ull;

    static void AlignVaRangeTo4KiB(
        UINT64 va, UINT64 len, UINT64& outBegin, UINT64& outEnd) noexcept
    {
        outBegin = va & ~(kPfnPageBytes - 1ull);
        const UINT64 rawEnd = (va <= UINT64_MAX - len) ? (va + len) : UINT64_MAX;
        outEnd = (rawEnd <= UINT64_MAX - (kPfnPageBytes - 1ull))
            ? ((rawEnd + (kPfnPageBytes - 1ull)) & ~(kPfnPageBytes - 1ull))
            : UINT64_MAX;
    }

    static bool PageAlignedRangesOverlapU64(
        UINT64 aStart, UINT64 aLen, UINT64 bStart, UINT64 bLen) noexcept
    {
        if (aLen == 0ull || bLen == 0ull) return false;
        UINT64 aBegin = 0ull, aEnd = 0ull, bBegin = 0ull, bEnd = 0ull;
        AlignVaRangeTo4KiB(aStart, aLen, aBegin, aEnd);
        AlignVaRangeTo4KiB(bStart, bLen, bBegin, bEnd);
        return aBegin < bEnd && bBegin < aEnd;
    }

    static void ExtractNormalizedPfnRuns(
        const std::vector<XMemCompatPhysicalLayoutSpan>& spans,
        const XMemCompatPhysicalAliasSlice& sl,
        std::vector<PfnRun>& outRuns)
    {
        outRuns.clear();
        outRuns.reserve(sl.spanCount);
        for (UINT32 si = 0u; si < sl.spanCount && (sl.firstSpan + si) < spans.size(); ++si) {
            const auto& sp = spans[sl.firstSpan + si];
            if (sp.firstPfn != 0ull && sp.bytes > 0ull) {
                const UINT64 offsetInPage = sp.cpuVa & (kPfnPageBytes - 1ull);
                const UINT64 covered = (sp.bytes <= UINT64_MAX - offsetInPage)
                    ? (sp.bytes + offsetInPage)
                    : UINT64_MAX;
                const UINT64 pages4k = (covered <= UINT64_MAX - (kPfnPageBytes - 1ull))
                    ? ((covered + (kPfnPageBytes - 1ull)) >> 12u)
                    : (covered >> 12u);
                if (pages4k > 0ull && sp.firstPfn <= UINT64_MAX - pages4k) {
                    outRuns.push_back(PfnRun{sp.firstPfn, sp.firstPfn + pages4k});
                }
            }
        }
        NormalizePfnRuns(outRuns);
    }

    static void MixSig128(uint64_t& lo, uint64_t& hi, uint64_t v) noexcept
    {
        auto splitMix = [](uint64_t x) noexcept -> uint64_t {
            x += 0x9E3779B97F4A7C15ull;
            x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
            x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
            return x ^ (x >> 31u);
        };
        lo = splitMix(lo ^ v);
        hi = splitMix(hi + lo + (v * 0xD1B54A32D192ED03ull));
    }

    static void HashPfnRuns(const std::vector<PfnRun>& runs, uint64_t& outLo, uint64_t& outHi) noexcept
    {
        uint64_t lo = 0x243F6A8885A308D3ull;
        uint64_t hi = 0x13198A2E03707344ull;
        MixSig128(lo, hi, static_cast<uint64_t>(runs.size()));
        for (const auto& r : runs) {
            MixSig128(lo, hi, r.firstPfn);
            MixSig128(lo, hi, r.endPfn);
        }
        outLo = lo;
        outHi = hi;
    }

    static bool QueryPlacedResourceAllocInfo(
        ID3D12Device& device,
        const D3D12_RESOURCE_DESC& nativeDesc,
        DXGI_FORMAT originalScarlettFormat,
        UINT64& outSizeBytes,
        UINT64& outAlignBytes) noexcept
    {
        outSizeBytes = 0ull;
        outAlignBytes = kPlacementGranularity;
        if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            const UINT64 width = (std::max)(nativeDesc.Width, UINT64{1ull});
            const UINT64 size = AlignUpU64(width, kPlacementGranularity);
            if (size == 0ull || size == UINT64_MAX) return false;
            outSizeBytes = size;
            outAlignBytes = kPlacementGranularity;
            return true;
        }
        const D3D12_RESOURCE_ALLOCATION_INFO baseInfo =
            device.GetResourceAllocationInfo(0u, 1u, &nativeDesc);
        if (baseInfo.SizeInBytes == 0ull || baseInfo.SizeInBytes == UINT64_MAX ||
            baseInfo.Alignment == 0ull) {
            return false;
        }
        UINT64 size = baseInfo.SizeInBytes;
        UINT64 align = (std::max)(baseInfo.Alignment, kPlacementGranularity);

        if (CanUseRelaxedPackedHdrCasting(nativeDesc, originalScarlettFormat) &&
            SupportsRelaxedFormatCasting(device)) {
            Microsoft::WRL::ComPtr<ID3D12Device12> dev12;
            if (SUCCEEDED(device.QueryInterface(IID_PPV_ARGS(dev12.GetAddressOf()))) && dev12) {
                std::array<DXGI_FORMAT, 4> castable{};
                const UINT32 castCount = BuildPackedHdrCastableFormatList(nativeDesc.Format, castable);
                if (castCount > 0u) {
                    const D3D12_RESOURCE_DESC1 desc1 = ToResourceDesc1(nativeDesc);
                    const DXGI_FORMAT* castPtr = castable.data();
                    const D3D12_RESOURCE_ALLOCATION_INFO info3 = dev12->GetResourceAllocationInfo3(
                        0u, 1u, &desc1, &castCount, &castPtr, nullptr);
                    if (info3.SizeInBytes != 0ull && info3.SizeInBytes != UINT64_MAX &&
                        info3.Alignment != 0ull) {
                        size = (std::max)(size, info3.SizeInBytes);
                        align = (std::max)(align, info3.Alignment);
                    }
                }
            }
        }
        if (nativeDesc.SampleDesc.Count > 1u) {
            align = (std::max)(align, UINT64{D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT});
        }
        size = AlignUpU64(size, kPlacementGranularity);
        if (size == 0ull || size == UINT64_MAX) return false;
        outSizeBytes = size;
        outAlignBytes = align;
        return true;
    }

    void ResolveXMemHooks(PhysicalLayoutBatchFn& outBatch, StableMappingGenFn& outGen) const noexcept
    {
        if (physicalLayoutProvider_.queryBatch != nullptr &&
            physicalLayoutProvider_.tryGetStableMappingGen != nullptr) {
            outBatch = physicalLayoutProvider_.queryBatch;
            outGen = physicalLayoutProvider_.tryGetStableMappingGen;
            return;
        }
        static std::atomic<PhysicalLayoutBatchFn> s_batchFn{nullptr};
        static std::atomic<StableMappingGenFn> s_genFn{nullptr};
        outBatch = s_batchFn.load(std::memory_order_acquire);
        outGen = s_genFn.load(std::memory_order_acquire);
        if (!outBatch || !outGen) {
            if (const HMODULE mod = ::GetModuleHandleW(L"xmem.dll")) {
                if (!outBatch) {
                    outBatch = reinterpret_cast<PhysicalLayoutBatchFn>(
                        ::GetProcAddress(mod, "XMemCompatQueryPhysicalLayoutBatch"));
                    if (outBatch) s_batchFn.store(outBatch, std::memory_order_release);
                }
                if (!outGen) {
                    outGen = reinterpret_cast<StableMappingGenFn>(
                        ::GetProcAddress(mod, "XMemCompatTryGetStableMappingGeneration"));
                    if (outGen) s_genFn.store(outGen, std::memory_order_release);
                }
            }
        }
    }

    static bool ExecuteLayoutBatch(
        PhysicalLayoutBatchFn batchFn,
        const std::vector<XMemCompatPhysicalAliasQuery>& queries,
        std::vector<XMemCompatPhysicalLayoutSpan>& outSpans,
        std::vector<XMemCompatPhysicalAliasSlice>& outSlices,
        UINT64& outObservedGen) noexcept
    {
        outSpans.clear();
        outSlices.clear();
        outObservedGen = 0ull;
        if (!batchFn || queries.empty()) return false;
        try {
            outSlices.resize(queries.size());
            UINT32 required = 0u;
            UINT64 mapGen = 0ull;
            batchFn(queries.data(), static_cast<UINT32>(queries.size()),
                    nullptr, 0u, outSlices.data(), &required, &mapGen);
            if (mapGen == 0ull || required > 524288u) return false;
            if (required == 0u) {
                for (auto& sl : outSlices) sl = XMemCompatPhysicalAliasSlice{0u, 0u};
                outObservedGen = mapGen;
                return true;
            }
            outSpans.resize(required);
            UINT32 req2 = required;
            UINT64 mapGen2 = 0ull;
            if (!batchFn(queries.data(), static_cast<UINT32>(queries.size()),
                         outSpans.data(), required, outSlices.data(), &req2, &mapGen2) ||
                mapGen2 == 0ull) {
                return false;
            }
            outObservedGen = mapGen2;
            return true;
        } catch (...) {
            return false;
        }
    }

    void RecordPlacedCounters(const D3D12_RESOURCE_DESC& desc) noexcept
    {
        placedCount_.fetch_add(1ull, std::memory_order_relaxed);
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            placedBuffers_.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            placedTextures_.fetch_add(1ull, std::memory_order_relaxed);
            if (IsRtOrDsTexture(desc)) {
                placedRtDsTextures_.fetch_add(1ull, std::memory_order_relaxed);
            } else {
                placedNonRtTextures_.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }

    // Hot O(1) path: consumes a planned placement from the active reservation layout
    // without re-querying XMem on unrelated global mappingGen bumps.
    bool TryConsumePlannedPlace(
        uint64_t candidateId,
        const D3D12_RESOURCE_DESC& nativeDesc,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        uint64_t* outHeapStorageId,
        bool& outNeedColdPath) noexcept
    {
        outNeedColdPath = false;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
        bool found = false;
        bool descMatch = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = layouts_.begin(); it != layouts_.end(); ++it) {
                const auto pit = it->places.find(candidateId);
                if (pit == it->places.end()) continue;
                found = true;
                const Place p = pit->second;
                descMatch = SamePlacementDesc(p.desc, nativeDesc) &&
                            p.heapIndex < it->heaps.size() &&
                            it->heaps[p.heapIndex] != nullptr;
                const auto mit = it->memberIndexByCandId.find(candidateId);
                if (descMatch) {
                    outHeap = it->heaps[p.heapIndex];
                    outOffset = p.offset;
                    outOwnBytes = p.ownBytes;
                    if (outHeapStorageId && p.heapIndex < it->heapStorageIds.size()) {
                        *outHeapStorageId = it->heapStorageIds[p.heapIndex];
                    }
                    if (it->lifetime) {
                        it->lifetime->pendingAttachCount.fetch_add(1ull, std::memory_order_acq_rel);
                    }
                    if (mit != it->memberIndexByCandId.end() && mit->second < it->members.size()) {
                        it->members[mit->second].consumed = true;
                    }
                } else if (mit != it->memberIndexByCandId.end() && mit->second < it->members.size()) {
                    it->members[mit->second].retired = true;
                }
                it->places.erase(pit);
                candidates_.erase(candidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                if (IsLayoutDrainableLocked(*it)) {
                    CollectHeapsForDrop(*it, droppedHeaps);
                    layouts_.erase(it);
                }
                break;
            }
            if (!found) {
                const auto cit = candidates_.find(candidateId);
                if (cit != candidates_.end()) {
                    // Only candidates belonging to the active reservation/placementGen
                    // enter the cold build/late-placement path.
                    outNeedColdPath =
                        (cit->second.regionBase == activeRegionBase_ &&
                         cit->second.regionSize == activeRegionSize_ &&
                         cit->second.placementGen == placementGen_);
                    if (!outNeedColdPath) {
                        candidates_.erase(cit);
                        liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    }
                }
            }
        }
        droppedHeaps.clear();
        if (found) {
            if (descMatch) {
                RecordPlacedCounters(nativeDesc);
                return true;
            }
            unlikeCount_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        return false;
    }

    // Must be called under layoutBuildMutex_ and OUTSIDE mutex_.
    // Handles a candidate in (regionBase, regionSize, placementGen) when a Layout
    // already exists for that reservation:
    //   1. If global XMem mappingGen bumped, probes up to 2 unretired layout members
    //      to detect a same-range pool remap; on remap, bumps placementGen and drops
    //      the old layout (returning outHandledByExistingLayout=false so a fresh
    //      layout builds immediately).
    //   2. Otherwise attempts incremental late placement into the existing heap
    //      (0 extra VRAM), or falls back to standalone without duplicating the heap.
    bool TryHandleLateOrRemapCandidate(
        ID3D12Device& device,
        uint64_t seedCandidateId,
        const D3D12_RESOURCE_DESC& seedNativeDesc,
        DXGI_FORMAT seedOrigScarlettFmt,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        uint64_t* outHeapStorageId,
        bool& outHandledByExistingLayout) noexcept
    {
        outHandledByExistingLayout = false;
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) {
            EraseCandidateUnlocked(seedCandidateId);
            outHandledByExistingLayout = true;
            return false;
        }

        try {
            struct ProbeMember {
                XMemCompatPhysicalAliasQuery query{};
                uint64_t sigLo = 0ull;
                uint64_t sigHi = 0ull;
            };

            Candidate seed{};
            uint64_t existingLayoutId = 0ull;
            UINT64 existingLayoutMapGen = 0ull;
            bool hasExistingLayout = false;
            bool allMembersRetired = true;
            bool vaConflictsWithCandidate = false;
            bool vaConflictsWithExistingMember = false;
            std::vector<ProbeMember> probes;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto cit = candidates_.find(seedCandidateId);
                if (cit == candidates_.end() || cit->second.assignedToLayout) return false;
                seed = cit->second;
                seed.desc = seedNativeDesc;
                seed.origScarlettFmt = seedOrigScarlettFmt;

                const Layout* existing = nullptr;
                for (const auto& l : layouts_) {
                    if (l.regionBase == seed.regionBase &&
                        l.regionSize == seed.regionSize &&
                        l.placementGen == seed.placementGen) {
                        existing = &l;
                        break;
                    }
                }
                if (!existing) {
                    return false;
                }
                hasExistingLayout = true;
                existingLayoutId = existing->layoutId;
                existingLayoutMapGen = existing->mappingGen;
                for (const auto& m : existing->members) {
                    if (!m.retired) {
                        allMembersRetired = false;
                        if (probes.size() < 2u) {
                            probes.push_back(ProbeMember{m.query, m.pfnSigLo, m.pfnSigHi});
                        }
                        if (!vaConflictsWithExistingMember &&
                            PageAlignedRangesOverlapU64(
                                seed.titleVa, seed.spanBytes,
                                m.query.startTitleVa, m.query.totalBytes)) {
                            vaConflictsWithExistingMember = true;
                        }
                    }
                }
                for (const auto& [cid, other] : candidates_) {
                    if (cid != seedCandidateId &&
                        other.regionBase == seed.regionBase &&
                        other.regionSize == seed.regionSize &&
                        other.placementGen == seed.placementGen &&
                        PageAlignedRangesOverlapU64(seed.titleVa, seed.spanBytes, other.titleVa, other.spanBytes) &&
                        (other.assignedToLayout || IsBetterVaPrimary(other, seed))) {
                        vaConflictsWithCandidate = true;
                        break;
                    }
                }
            }
            if (!hasExistingLayout) return false;
            const bool vaConflictKnown = vaConflictsWithCandidate || vaConflictsWithExistingMember;

            UINT64 curMapGen = 0ull;
            if (!genFn(&curMapGen) || curMapGen == 0ull) {
                if (vaConflictKnown) {
                    sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    busyCount_.fetch_add(1ull, std::memory_order_relaxed);
                }
                EraseCandidateUnlocked(seedCandidateId);
                outHandledByExistingLayout = true;
                return false;
            }

            const bool shouldProbeRemap = (curMapGen != existingLayoutMapGen);
            if (!shouldProbeRemap && vaConflictKnown) {
                sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                EraseCandidateUnlocked(seedCandidateId);
                outHandledByExistingLayout = true;
                return false;
            }
            std::vector<XMemCompatPhysicalAliasQuery> queries;
            queries.reserve(1u + (shouldProbeRemap ? probes.size() : 0u));
            queries.push_back(XMemCompatPhysicalAliasQuery{seed.titleVa, static_cast<SIZE_T>(seed.spanBytes)});
            if (shouldProbeRemap) {
                for (const auto& p : probes) queries.push_back(p.query);
            }

            std::vector<XMemCompatPhysicalLayoutSpan> spans;
            std::vector<XMemCompatPhysicalAliasSlice> slices;
            UINT64 obsGen = 0ull;
            if (!ExecuteLayoutBatch(batchFn, queries, spans, slices, obsGen)) {
                if (vaConflictKnown) {
                    sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                } else {
                    busyCount_.fetch_add(1ull, std::memory_order_relaxed);
                }
                EraseCandidateUnlocked(seedCandidateId);
                outHandledByExistingLayout = true;
                return false;
            }

            std::vector<PfnRun> seedRuns;
            ExtractNormalizedPfnRuns(spans, slices[0], seedRuns);

            bool poolRemapped = false;
            if (shouldProbeRemap) {
                std::vector<PfnRun> probeRuns;
                for (size_t pi = 0u; pi < probes.size(); ++pi) {
                    ExtractNormalizedPfnRuns(spans, slices[1u + pi], probeRuns);
                    if (probeRuns.empty()) {
                        poolRemapped = true;
                        break;
                    }
                    uint64_t plo = 0ull, phi = 0ull;
                    HashPfnRuns(probeRuns, plo, phi);
                    if (plo != probes[pi].sigLo || phi != probes[pi].sigHi) {
                        poolRemapped = true;
                        break;
                    }
                }
            }

            // Query alloc info before acquiring mutex_.
            UINT64 sz = 0ull, al = kPlacementGranularity;
            const bool hasAllocInfo = !seedRuns.empty() && QueryPlacedResourceAllocInfo(
                device, seedNativeDesc, seedOrigScarlettFmt, sz, al);
            uint64_t seedSigLo = 0ull, seedSigHi = 0ull;
            if (!seedRuns.empty()) {
                HashPfnRuns(seedRuns, seedSigLo, seedSigHi);
            }

            std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
            bool triggerFreshRebuild = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto lit = std::find_if(layouts_.begin(), layouts_.end(), [&](const Layout& l) noexcept {
                    return l.layoutId == existingLayoutId;
                });
                if (lit == layouts_.end()) {
                    return false;
                }
                if (!poolRemapped && shouldProbeRemap && allMembersRetired &&
                    !seedRuns.empty() && !HasPfnOverlap(seedRuns, lit->unionPfnRuns)) {
                    poolRemapped = true;
                }
                if (poolRemapped) {
                    // Pool reservation was remapped in place with new physical pages:
                    // bump placementGen, drop the old layout (live placed resources
                    // retain old heaps until destroyed), and re-stamp cold candidates.
                    ++placementGen_;
                    currentPlacementGen_.store(placementGen_, std::memory_order_release);
                    poolResets_.fetch_add(1ull, std::memory_order_relaxed);
                    DropObsoleteLayoutsLocked(seed.regionBase, seed.regionSize, placementGen_, droppedHeaps);
                    for (auto& [cid, cand] : candidates_) {
                        if (cand.regionBase == seed.regionBase && cand.regionSize == seed.regionSize) {
                            cand.placementGen = placementGen_;
                            cand.assignedToLayout = false;
                        }
                    }
                    triggerFreshRebuild = true;
                } else {
                    // Same pool, unchanged PFNs: refresh cached mappingGen and attempt
                    // incremental late placement into the existing heap (0 extra VRAM).
                    lit->mappingGen = obsGen;
                    outHandledByExistingLayout = true;
                    if (seedRuns.empty() || !hasAllocInfo || vaConflictsWithCandidate) {
                        if (vaConflictsWithCandidate) {
                            sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                        } else {
                            lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        candidates_.erase(seedCandidateId);
                        liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                        return false;
                    }

                    Layout& layout = *lit;
                    const size_t bucket = HeapBucketForDesc(seedNativeDesc, layout.oneHeap);
                    if (bucket >= layout.heaps.size() || !layout.heaps[bucket] ||
                        al > layout.heapAligns[bucket] || sz > layout.heapSizes[bucket]) {
                        lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                        candidates_.erase(seedCandidateId);
                        liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                        return false;
                    }

                    std::vector<uint8_t> sharesMember(layout.members.size(), 0u);
                    for (size_t j = 0u; j < layout.members.size(); ++j) {
                        const auto& m = layout.members[j];
                        if (m.retired) continue;
                        if (PageAlignedRangesOverlapU64(seed.titleVa, seed.spanBytes, m.query.startTitleVa, m.query.totalBytes)) {
                            sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                            candidates_.erase(seedCandidateId);
                            liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                            return false;
                        }
                        if (HasPfnOverlap(seedRuns, m.pfnRuns)) {
                            sharesMember[j] = 1u;
                        }
                    }

                    UINT64 chosen = 0ull;
                    bool foundSpot = false;
                    const auto& bucketEnds = layout.heapEnds[bucket];
                    const UINT64 heapCap = layout.heapSizes[bucket];
                    for (UINT64 e : bucketEnds) {
                        const UINT64 at = AlignUpU64(e, al);
                        if (at == UINT64_MAX || sz > heapCap || at > heapCap - sz) continue;
                        const UINT64 atEnd = at + sz;
                        bool conflict = false;
                        for (size_t j = 0u; j < layout.members.size(); ++j) {
                            const auto& m = layout.members[j];
                            if (m.retired || m.heapIndex != bucket) continue;
                            if (m.to <= at || m.from >= atEnd) continue;
                            if (sharesMember[j] == 0u) {
                                conflict = true;
                                break;
                            }
                        }
                        if (!conflict) {
                            chosen = at;
                            foundSpot = true;
                            break;
                        }
                    }
                    if (!foundSpot) {
                        lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                        candidates_.erase(seedCandidateId);
                        liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                        return false;
                    }

                    const UINT64 endOff = chosen + sz;
                    LayoutMember nm{};
                    nm.candidateId = seedCandidateId;
                    nm.query = queries[0];
                    nm.pfnSigLo = seedSigLo;
                    nm.pfnSigHi = seedSigHi;
                    nm.pfnRuns = std::move(seedRuns);
                    nm.heapIndex = bucket;
                    nm.from = chosen;
                    nm.to = endOff;
                    nm.consumed = true;
                    nm.retired = false;
                    MergePfnRunsInto(layout.unionPfnRuns, nm.pfnRuns);
                    const size_t newIdx = layout.members.size();
                    layout.members.push_back(std::move(nm));
                    layout.memberIndexByCandId[seedCandidateId] = newIdx;
                    auto& endsMut = layout.heapEnds[bucket];
                    const auto insIt = std::lower_bound(endsMut.begin(), endsMut.end(), endOff);
                    if (insIt == endsMut.end() || *insIt != endOff) {
                        endsMut.insert(insIt, endOff);
                    }
                    if (layout.lifetime) {
                        layout.lifetime->pendingAttachCount.fetch_add(1ull, std::memory_order_acq_rel);
                    }
                    candidates_.erase(seedCandidateId);
                    liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    outHeap = layout.heaps[bucket];
                    outOffset = chosen;
                    outOwnBytes = sz;
                    if (outHeapStorageId && bucket < layout.heapStorageIds.size()) {
                        *outHeapStorageId = layout.heapStorageIds[bucket];
                    }
                    RecordPlacedCounters(seedNativeDesc);
                    latePlacedCount_.fetch_add(1ull, std::memory_order_relaxed);
                    cumulativeOwnBytes_.fetch_add(sz, std::memory_order_relaxed);
                    return true;
                }
            }
            droppedHeaps.clear();
            if (triggerFreshRebuild) {
                outHandledByExistingLayout = false;
            }
            return false;
        } catch (...) {
            EraseCandidateUnlocked(seedCandidateId);
            outHandledByExistingLayout = true;
            return false;
        }
    }

    // Must be called under layoutBuildMutex_ and OUTSIDE mutex_.
    // Lays out ALL mapped members of (regionBase, regionSize, placementGen) in one
    // unified packing pass (1 heap on Tier 2, 3 heaps on Tier 1).
    bool BuildReservationLayoutAndConsume(
        ID3D12Device& device,
        uint64_t seedCandidateId,
        const D3D12_RESOURCE_DESC& seedNativeDesc,
        DXGI_FORMAT seedOrigScarlettFmt,
        const BudgetHooks& budgetHooks,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        uint64_t* outHeapStorageId) noexcept
    {
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) {
            EraseCandidateUnlocked(seedCandidateId);
            return false;
        }

        try {
            UINT64 targetRegionBase = 0ull;
            UINT64 targetRegionSize = 0ull;
            uint64_t targetPlacementGen = 0ull;
            std::vector<Candidate> snapshot;
            size_t seedIdx = SIZE_MAX;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto seedIt = candidates_.find(seedCandidateId);
                if (seedIt == candidates_.end() || seedIt->second.assignedToLayout) {
                    return false;
                }
                targetRegionBase = seedIt->second.regionBase;
                targetRegionSize = seedIt->second.regionSize;
                targetPlacementGen = seedIt->second.placementGen;
                const RefusedKey rkey{targetRegionBase, targetRegionSize, targetPlacementGen};
                if (std::find(refused_.begin(), refused_.end(), rkey) != refused_.end()) {
                    candidates_.erase(seedIt);
                    liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    return false;
                }
                snapshot.reserve(candidates_.size());
                for (const auto& [id, cand] : candidates_) {
                    if (cand.assignedToLayout) continue;
                    if (cand.regionBase != targetRegionBase ||
                        cand.regionSize != targetRegionSize ||
                        cand.placementGen != targetPlacementGen) {
                        continue;
                    }
                    Candidate copy = cand;
                    if (id == seedCandidateId) {
                        copy.desc = seedNativeDesc;
                        copy.origScarlettFmt = seedOrigScarlettFmt;
                        seedIdx = snapshot.size();
                    }
                    snapshot.push_back(copy);
                }
            }
            if (seedIdx == SIZE_MAX || snapshot.size() < 2u) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            const size_t nSnap = snapshot.size();
            // Keep at most ONE primary winner per 4 KiB page-aligned VA-overlap cluster
            // (RT/DS > larger span > newest id) so secondary same-VA format-alias views
            // and concurrently-live sub-page allocations sharing a 4 KiB page never
            // falsely alias in the heap.
            std::vector<uint8_t> sameVaConflict(nSnap, 0u);
            {
                std::vector<std::pair<UINT64, UINT64>> alignedVa(nSnap);
                std::vector<size_t> vaOrder(nSnap);
                for (size_t i = 0u; i < nSnap; ++i) {
                    vaOrder[i] = i;
                    AlignVaRangeTo4KiB(
                        snapshot[i].titleVa, snapshot[i].spanBytes,
                        alignedVa[i].first, alignedVa[i].second);
                }
                std::sort(vaOrder.begin(), vaOrder.end(), [&](size_t a, size_t b) noexcept {
                    if (alignedVa[a].first != alignedVa[b].first) return alignedVa[a].first < alignedVa[b].first;
                    if (alignedVa[a].second != alignedVa[b].second) return alignedVa[a].second > alignedVa[b].second;
                    if (snapshot[a].titleVa != snapshot[b].titleVa) return snapshot[a].titleVa < snapshot[b].titleVa;
                    return snapshot[a].spanBytes > snapshot[b].spanBytes;
                });
                size_t clusterBegin = 0u;
                while (clusterBegin < vaOrder.size()) {
                    const size_t firstIdx = vaOrder[clusterBegin];
                    UINT64 clusterMaxEnd = alignedVa[firstIdx].second;
                    size_t bestIdx = firstIdx;
                    size_t clusterEnd = clusterBegin + 1u;
                    while (clusterEnd < vaOrder.size()) {
                        const size_t idx = vaOrder[clusterEnd];
                        if (alignedVa[idx].first >= clusterMaxEnd) break;
                        if (alignedVa[idx].second > clusterMaxEnd) clusterMaxEnd = alignedVa[idx].second;
                        if (IsBetterVaPrimary(snapshot[idx], snapshot[bestIdx])) {
                            bestIdx = idx;
                        }
                        ++clusterEnd;
                    }
                    if (clusterEnd - clusterBegin > 1u) {
                        for (size_t k = clusterBegin; k < clusterEnd; ++k) {
                            const size_t idx = vaOrder[k];
                            if (idx != bestIdx) {
                                sameVaConflict[idx] = 1u;
                            }
                        }
                    }
                    clusterBegin = clusterEnd;
                }
            }
            if (sameVaConflict[seedIdx] != 0u) {
                sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            std::vector<XMemCompatPhysicalAliasQuery> queries;
            queries.reserve(nSnap);
            for (const auto& c : snapshot) {
                queries.push_back(XMemCompatPhysicalAliasQuery{c.titleVa, static_cast<SIZE_T>(c.spanBytes)});
            }
            std::vector<XMemCompatPhysicalLayoutSpan> spans;
            std::vector<XMemCompatPhysicalAliasSlice> slices;
            UINT64 mapGen = 0ull;
            if (!ExecuteLayoutBatch(batchFn, queries, spans, slices, mapGen)) {
                busyCount_.fetch_add(1ull, std::memory_order_relaxed);
                EraseCandidateUnlocked(seedCandidateId);
                return false;
            }
            if (spans.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            std::vector<std::vector<PfnRun>> snapRuns(nSnap);
            struct TaggedPfnRun {
                UINT64 firstPfn = 0ull;
                UINT64 endPfn = 0ull;
                uint32_t snapIdx = 0u;
            };
            std::vector<TaggedPfnRun> runs;
            runs.reserve(spans.size());
            std::vector<uint32_t> mappedSnapIndices;
            mappedSnapIndices.reserve(nSnap);
            for (uint32_t i = 0u; i < static_cast<uint32_t>(nSnap); ++i) {
                if (sameVaConflict[i] != 0u) continue;
                ExtractNormalizedPfnRuns(spans, slices[i], snapRuns[i]);
                if (snapRuns[i].empty()) continue;
                mappedSnapIndices.push_back(i);
                for (const auto& r : snapRuns[i]) {
                    runs.push_back(TaggedPfnRun{r.firstPfn, r.endPfn, i});
                }
            }
            if (snapRuns[seedIdx].empty() || mappedSnapIndices.size() < 2u) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            std::sort(runs.begin(), runs.end(), [](const TaggedPfnRun& a, const TaggedPfnRun& b) noexcept {
                if (a.firstPfn != b.firstPfn) return a.firstPfn < b.firstPfn;
                if (a.endPfn != b.endPfn) return a.endPfn < b.endPfn;
                return a.snapIdx < b.snapIdx;
            });

            std::vector<std::vector<uint32_t>> adj(nSnap);
            struct ActiveRun {
                UINT64 endPfn = 0ull;
                uint32_t snapIdx = 0u;
            };
            std::vector<ActiveRun> active;
            active.reserve(64u);
            for (const auto& r : runs) {
                size_t writePos = 0u;
                for (size_t k = 0u; k < active.size(); ++k) {
                    if (active[k].endPfn > r.firstPfn) {
                        const uint32_t u = r.snapIdx;
                        const uint32_t v = active[k].snapIdx;
                        if (u != v &&
                            !PageAlignedRangesOverlapU64(snapshot[u].titleVa, snapshot[u].spanBytes,
                                                         snapshot[v].titleVa, snapshot[v].spanBytes)) {
                            adj[u].push_back(v);
                            adj[v].push_back(u);
                        }
                        if (writePos != k) active[writePos] = active[k];
                        ++writePos;
                    }
                }
                active.resize(writePos);
                active.push_back(ActiveRun{r.endPfn, r.snapIdx});
            }
            for (auto& nb : adj) {
                if (nb.size() > 1u) {
                    std::sort(nb.begin(), nb.end());
                    nb.erase(std::unique(nb.begin(), nb.end()), nb.end());
                }
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
            const bool tierCapAllowsOneHeap =
                (maxResourceHeapTier_ == static_cast<D3D12_RESOURCE_HEAP_TIER>(0)) ||
                (maxResourceHeapTier_ >= D3D12_RESOURCE_HEAP_TIER_2);
            const bool oneHeap = tierCapAllowsOneHeap &&
                SUCCEEDED(device.CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS, &opts, static_cast<UINT>(sizeof(opts)))) &&
                opts.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2;
            const size_t bucketCount = oneHeap ? 1u : 3u;

            struct PackNode {
                uint32_t snapIdx = 0u;
                uint64_t candidateId = 0ull;
                UINT64 titleVa = 0ull;
                D3D12_RESOURCE_DESC desc{};
                UINT64 size = 0ull;
                UINT64 align = kPlacementGranularity;
                size_t bucket = 0u;
            };
            std::vector<PackNode> nodes;
            nodes.reserve(mappedSnapIndices.size());
            std::vector<int32_t> snapToNode(nSnap, -1);
            for (uint32_t sIdx : mappedSnapIndices) {
                const auto& c = snapshot[sIdx];
                UINT64 sz = 0ull, al = kPlacementGranularity;
                if (!QueryPlacedResourceAllocInfo(device, c.desc, c.origScarlettFmt, sz, al)) {
                    continue;
                }
                const size_t bucket = HeapBucketForDesc(c.desc, oneHeap);
                snapToNode[sIdx] = static_cast<int32_t>(nodes.size());
                nodes.push_back(PackNode{sIdx, c.id, c.titleVa, c.desc, sz, al, bucket});
            }

            const int32_t seedNode = snapToNode[seedIdx];
            if (seedNode < 0 || nodes.size() < 2u) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            const size_t m = nodes.size();
            std::vector<uint8_t> shares(m * m, 0u);
            for (size_t a = 0u; a < m; ++a) {
                for (uint32_t nbSnap : adj[nodes[a].snapIdx]) {
                    const int32_t b = snapToNode[nbSnap];
                    if (b >= 0 && static_cast<size_t>(b) != a) {
                        shares[a * m + static_cast<size_t>(b)] = 1u;
                    }
                }
            }

            std::vector<size_t> order(m);
            for (size_t i = 0u; i < m; ++i) order[i] = i;
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) noexcept {
                if (nodes[a].size != nodes[b].size) return nodes[a].size > nodes[b].size;
                if (nodes[a].titleVa != nodes[b].titleVa) return nodes[a].titleVa < nodes[b].titleVa;
                return nodes[a].candidateId < nodes[b].candidateId;
            });

            struct PlacedRange {
                UINT64 from = 0ull;
                UINT64 to = 0ull;
                size_t nodeIdx = 0u;
            };
            std::vector<std::vector<PlacedRange>> placed(bucketCount);
            std::vector<std::vector<UINT64>> ends(bucketCount);
            for (size_t b = 0u; b < bucketCount; ++b) ends[b].push_back(0ull);
            std::vector<UINT64> offsets(m, 0ull);

            for (size_t a : order) {
                const PackNode& node = nodes[a];
                auto& bucketPlaced = placed[node.bucket];
                auto& bucketEnds = ends[node.bucket];
                UINT64 chosen = 0ull;
                bool foundSpot = false;
                for (UINT64 e : bucketEnds) {
                    const UINT64 at = AlignUpU64(e, node.align);
                    if (at == UINT64_MAX || node.size > UINT64_MAX - at) continue;
                    const UINT64 atEnd = at + node.size;
                    bool conflict = false;
                    for (const auto& pr : bucketPlaced) {
                        if (pr.to <= at || pr.from >= atEnd) continue;
                        if (shares[a * m + pr.nodeIdx] == 0u) {
                            conflict = true;
                            break;
                        }
                    }
                    if (!conflict) {
                        chosen = at;
                        foundSpot = true;
                        break;
                    }
                }
                if (!foundSpot) {
                    EraseCandidateUnlocked(seedCandidateId);
                    return false;
                }
                offsets[a] = chosen;
                const UINT64 endOff = chosen + node.size;
                bucketPlaced.push_back(PlacedRange{chosen, endOff, a});
                const auto insIt = std::lower_bound(bucketEnds.begin(), bucketEnds.end(), endOff);
                if (insIt == bucketEnds.end() || *insIt != endOff) {
                    bucketEnds.insert(insIt, endOff);
                }
            }

            UINT64 totalOwnBytes = 0ull;
            for (const auto& node : nodes) totalOwnBytes += node.size;

            std::vector<UINT64> bucketHeapSizes(bucketCount, 0ull);
            std::vector<UINT64> bucketHeapAligns(bucketCount, kPlacementGranularity);
            UINT64 totalHeapBytes = 0ull;
            for (size_t b = 0u; b < bucketCount; ++b) {
                if (placed[b].empty()) continue;
                UINT64 top = 0ull;
                UINT64 maxAlign = kPlacementGranularity;
                for (const auto& pr : placed[b]) {
                    if (pr.to > top) top = pr.to;
                    if (nodes[pr.nodeIdx].align > maxAlign) maxAlign = nodes[pr.nodeIdx].align;
                }
                const UINT64 heapSz = AlignUpU64((std::max)(top, kPlacementGranularity), maxAlign);
                if (heapSz == 0ull || heapSz == UINT64_MAX) {
                    EraseCandidateUnlocked(seedCandidateId);
                    return false;
                }
                bucketHeapSizes[b] = heapSz;
                bucketHeapAligns[b] = maxAlign;
                totalHeapBytes += heapSz;
            }
            if (totalHeapBytes == 0ull) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                return false;
            }

            const uint64_t newLayoutId = nextLayoutId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            auto layoutLife = std::make_shared<LayoutLifetime>();
            layoutLife->layoutId = newLayoutId;

            const std::array<D3D12_HEAP_FLAGS, 3> flags = oneHeap
                ? std::array<D3D12_HEAP_FLAGS, 3>{
                      D3D12_HEAP_FLAG_NONE,
                      D3D12_HEAP_FLAG_NONE,
                      D3D12_HEAP_FLAG_NONE}
                : std::array<D3D12_HEAP_FLAGS, 3>{
                      D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES,
                      D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES,
                      D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};

            std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> createdHeaps(bucketCount);
            std::vector<uint64_t> createdStorageIds(bucketCount, 0ull);
            for (size_t b = 0u; b < bucketCount; ++b) {
                if (bucketHeapSizes[b] == 0ull) continue;
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = bucketHeapSizes[b];
                hd.Properties = D3D12_HEAP_PROPERTIES{
                    D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                hd.Alignment = bucketHeapAligns[b];
                hd.Flags = flags[b];
                Microsoft::WRL::ComPtr<ID3D12Heap> heap;
                if (FAILED(device.CreateHeap(&hd, IID_PPV_ARGS(heap.GetAddressOf()))) || !heap) {
                    noHeapCount_.fetch_add(1ull, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lock(mutex_);
                    refused_.push_back(RefusedKey{targetRegionBase, targetRegionSize, targetPlacementGen});
                    candidates_.erase(seedCandidateId);
                    liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    return false;
                }
                (void)heap->SetName(L"ScarlettAliasPoolHeap");
                if (budgetHooks.onHeapCreated &&
                    FAILED(budgetHooks.onHeapCreated(budgetHooks.ctx, heap.Get()))) {
                    noHeapCount_.fetch_add(1ull, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lock(mutex_);
                    refused_.push_back(RefusedKey{targetRegionBase, targetRegionSize, targetPlacementGen});
                    candidates_.erase(seedCandidateId);
                    liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    return false;
                }
                const uint64_t storageId = ScarlettResource::AllocatePhysicalStorageId();
                Microsoft::WRL::ComPtr<LiveHeapMetricTag> mtag;
                mtag.Attach(new (std::nothrow) LiveHeapMetricTag(
                    weak_from_this(), layoutLife, hd.SizeInBytes, storageId));
                if (!mtag || FAILED(heap->SetPrivateDataInterface(kLiveHeapMetricGuid, mtag.Get()))) {
                    EraseCandidateUnlocked(seedCandidateId);
                    return false;
                }
                mtag->Arm();
                createdHeaps[b] = std::move(heap);
                createdStorageIds[b] = storageId;
            }

            const PackNode& seedPack = nodes[static_cast<size_t>(seedNode)];
            outHeap = createdHeaps[seedPack.bucket];
            outOffset = offsets[static_cast<size_t>(seedNode)];
            outOwnBytes = seedPack.size;
            if (outHeapStorageId) {
                *outHeapStorageId = createdStorageIds[seedPack.bucket];
            }
            if (!outHeap) {
                EraseCandidateUnlocked(seedCandidateId);
                return false;
            }

            Layout layout{};
            layout.layoutId = newLayoutId;
            layout.regionBase = targetRegionBase;
            layout.regionSize = targetRegionSize;
            layout.placementGen = targetPlacementGen;
            layout.mappingGen = mapGen;
            layout.oneHeap = oneHeap;
            layout.lifetime = std::move(layoutLife);
            layout.heaps = std::move(createdHeaps);
            layout.heapStorageIds = std::move(createdStorageIds);
            layout.heapSizes = std::move(bucketHeapSizes);
            layout.heapAligns = std::move(bucketHeapAligns);
            layout.heapEnds = std::move(ends);
            layout.members.reserve(m);
            layout.memberIndexByCandId.reserve(m);
            layout.places.reserve(m);

            for (size_t a = 0u; a < m; ++a) {
                const uint32_t sIdx = nodes[a].snapIdx;
                LayoutMember lm{};
                lm.candidateId = nodes[a].candidateId;
                lm.query = queries[sIdx];
                lm.pfnRuns = std::move(snapRuns[sIdx]);
                HashPfnRuns(lm.pfnRuns, lm.pfnSigLo, lm.pfnSigHi);
                lm.heapIndex = nodes[a].bucket;
                lm.from = offsets[a];
                lm.to = offsets[a] + nodes[a].size;
                lm.consumed = (static_cast<int32_t>(a) == seedNode);
                lm.retired = false;
                MergePfnRunsInto(layout.unionPfnRuns, lm.pfnRuns);
                layout.memberIndexByCandId[lm.candidateId] = a;
                layout.members.push_back(std::move(lm));
            }

            std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (activeRegionBase_ != targetRegionBase ||
                    activeRegionSize_ != targetRegionSize ||
                    placementGen_ != targetPlacementGen) {
                    // Pool reset raced with our layout build: still honor seed's
                    // placement (seed holds outHeap cleanly via PlacedResourceTag)
                    // without storing an obsolete layout in layouts_.
                    layout.lifetime->pendingAttachCount.fetch_add(1ull, std::memory_order_acq_rel);
                    CollectHeapsForDrop(layout, droppedHeaps);
                } else {
                    DropObsoleteLayoutsLocked(targetRegionBase, targetRegionSize, targetPlacementGen, droppedHeaps);
                    candidates_.erase(seedCandidateId);
                    layout.lifetime->pendingAttachCount.fetch_add(1ull, std::memory_order_acq_rel);
                    for (size_t a = 0u; a < m; ++a) {
                        if (static_cast<int32_t>(a) == seedNode) continue;
                        const uint64_t cid = nodes[a].candidateId;
                        const auto cit = candidates_.find(cid);
                        if (cit == candidates_.end() || cit->second.assignedToLayout ||
                            cit->second.placementGen != targetPlacementGen) {
                            layout.members[a].retired = true;
                            continue;
                        }
                        cit->second.assignedToLayout = true;
                        layout.places.emplace(cid, Place{
                            nodes[a].bucket, offsets[a], nodes[a].size, nodes[a].desc});
                    }
                    liveMemberCount_.store(static_cast<UINT64>(candidates_.size()), std::memory_order_relaxed);
                    layouts_.push_back(std::move(layout));
                }
            }
            droppedHeaps.clear();

            layoutsBuilt_.fetch_add(1ull, std::memory_order_relaxed);
            RecordPlacedCounters(seedNativeDesc);
            lastLayoutMembers_.store(static_cast<UINT64>(m), std::memory_order_relaxed);
            lastLayoutOwnBytes_.store(totalOwnBytes, std::memory_order_relaxed);
            lastLayoutHeapBytes_.store(totalHeapBytes, std::memory_order_relaxed);
            cumulativeOwnBytes_.fetch_add(totalOwnBytes, std::memory_order_relaxed);
            cumulativeHeapBytes_.fetch_add(totalHeapBytes, std::memory_order_relaxed);
            lastLayoutTier_.store(oneHeap ? 2ull : 1ull, std::memory_order_relaxed);
            return true;
        } catch (...) {
            EraseCandidateUnlocked(seedCandidateId);
            return false;
        }
    }

    const D3D12_RESOURCE_HEAP_TIER maxResourceHeapTier_ = static_cast<D3D12_RESOURCE_HEAP_TIER>(0);
    const PhysicalLayoutProvider physicalLayoutProvider_{};
    std::atomic<uint64_t> nextCandidateId_{0ull};
    std::atomic<uint64_t> nextLayoutId_{0ull};
    mutable std::mutex mutex_;
    std::mutex layoutBuildMutex_;
    UINT64 activeRegionBase_ = 0ull;
    UINT64 activeRegionSize_ = 0ull;
    uint64_t placementGen_ = 1ull;
    std::unordered_map<uint64_t, Candidate> candidates_;
    std::vector<Layout> layouts_;
    std::vector<RefusedKey> refused_;

    std::atomic<UINT64> layoutsBuilt_{0ull};
    std::atomic<UINT64> placedCount_{0ull};
    std::atomic<UINT64> placedTextures_{0ull};
    std::atomic<UINT64> placedBuffers_{0ull};
    std::atomic<UINT64> latePlacedCount_{0ull};
    std::atomic<UINT64> lateFallbackCount_{0ull};
    std::atomic<UINT64> sameVaRejectedCount_{0ull};
    std::atomic<UINT64> unlikeCount_{0ull};
    std::atomic<UINT64> busyCount_{0ull};
    std::atomic<UINT64> noHeapCount_{0ull};
    std::atomic<UINT64> refusedCount_{0ull};
    std::atomic<UINT64> poolResets_{0ull};
    std::atomic<UINT64> liveMemberCount_{0ull};
    std::atomic<UINT64> liveHeapCount_{0ull};
    std::atomic<UINT64> liveHeapBytes_{0ull};
    std::atomic<UINT64> lastLayoutMembers_{0ull};
    std::atomic<UINT64> lastLayoutOwnBytes_{0ull};
    std::atomic<UINT64> lastLayoutHeapBytes_{0ull};
    std::atomic<UINT64> cumulativeOwnBytes_{0ull};
    std::atomic<UINT64> cumulativeHeapBytes_{0ull};
    std::atomic<UINT64> currentPlacementGen_{1ull};
    std::atomic<UINT64> placedRtDsTextures_{0ull};
    std::atomic<UINT64> placedNonRtTextures_{0ull};
    std::atomic<UINT64> retiredHeapCount_{0ull};
    std::atomic<UINT64> retiredHeapBytes_{0ull};
    std::atomic<UINT64> standaloneFallbackCount_{0ull};
    std::atomic<UINT64> standaloneFallbackBytes_{0ull};
    std::atomic<UINT64> lastLayoutTier_{0ull};
};

} // namespace pc_compat
