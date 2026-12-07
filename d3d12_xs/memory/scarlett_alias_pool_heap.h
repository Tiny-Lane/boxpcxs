#pragma once

#include "../scarlett_resource_format_policy.h"
#include "../scarlett_resource_proxy.h"
#include "../scarlett_vram_budget.h"
#include "scarlett_backing_budget.h"
#include "../../xmem/xmem_region_metadata.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat {

// Physical-PFN-aware placed resource heap packer for Xbox Scarlett alias-pool
// transient textures (RT/DS + explicit UAV textures).
//
// Invariants:
// 1. Two textures overlap in a shared D3D12 DEFAULT ID3D12Heap ONLY IF their
//    Xbox virtual address ranges are strictly disjoint AND XMem's physical
//    layout proves they share at least one live 4 KiB PFN. At most one primary
//    texture per VA-overlap cluster enters the alias heap; secondary same-VA
//    format-alias views stay standalone committed so they never corrupt each
//    other or CrossFormatAliasTwins.
// 2. Global XMem mapping-generation bumps from unrelated streaming maps refresh
//    existing layouts in-place after per-member PFN revalidation -- never dropping
//    a live heap to allocate duplicate overlapping heaps.
// 3. Late-registered candidates sharing PFNs with a live layout are packed
//    incrementally into that existing heap (0 extra bytes) or fall back to
//    standalone committed -- two live layouts never cover overlapping PFNs.
// 4. Total live alias-pool heap bytes are strictly bounded by maxLiveHeapBytes_
//    (default 704 MiB).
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

    static constexpr UINT64 kDefaultMaxLiveHeapBytes = 704ull * 1024ull * 1024ull;

    struct Stats {
        UINT64 layoutsBuilt = 0ull;
        UINT64 placedCount = 0ull;
        UINT64 latePlacedCount = 0ull;
        UINT64 lateFallbackCount = 0ull;
        UINT64 sameVaRejectedCount = 0ull;
        UINT64 capRefusedCount = 0ull;
        UINT64 unlikeCount = 0ull;
        UINT64 refusedCount = 0ull;
        UINT64 liveHeapCount = 0ull;
        UINT64 liveHeapBytes = 0ull;
        UINT64 lastLayoutMembers = 0ull;
        UINT64 lastLayoutOwnBytes = 0ull;
        UINT64 lastLayoutHeapBytes = 0ull;
        UINT64 cumulativeOwnBytes = 0ull;
        UINT64 cumulativeHeapBytes = 0ull;
    };

    static constexpr GUID kParentHeapGuid = {
        0x8e0b2f64u, 0x6c1du, 0x4e57u,
        {0x9au, 0x33u, 0x51u, 0xd0u, 0xc7u, 0xa4u, 0xe2u, 0xb9u}};

    static constexpr GUID kLiveHeapMetricGuid = {
        0x4c91a73bu, 0x2d08u, 0x4f19u,
        {0x8bu, 0x52u, 0x63u, 0xe1u, 0x90u, 0x47u, 0x1au, 0xd5u}};

    ScarlettAliasPoolHeap() noexcept = default;
    ~ScarlettAliasPoolHeap() noexcept = default;

    ScarlettAliasPoolHeap(const ScarlettAliasPoolHeap&) = delete;
    ScarlettAliasPoolHeap& operator=(const ScarlettAliasPoolHeap&) = delete;

    // Test-only overrides for deterministic GPU unit testing without xmem.dll.
    void SetPhysicalLayoutHooksForTesting(
        PhysicalLayoutBatchFn batchFn, StableMappingGenFn genFn) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        testBatchFn_ = batchFn;
        testGenFn_ = genFn;
    }

    void SetMaxLiveHeapBytesForTesting(UINT64 maxBytes) noexcept
    {
        maxLiveHeapBytes_.store(maxBytes, std::memory_order_relaxed);
    }

    // Registers a lazy alias-pool texture candidate created via CreateResourceFromAddressX.
    // spanBytes MUST be <= the true Xbox allocation size (never expanded desktop bytes).
    // explicitGpuTarget is true for RT/DS/explicit-UAV textures.
    // Returns a non-zero candidateId on success, 0 on OOM/invalid input.
    [[nodiscard]] uint64_t RegisterCandidate(
        UINT64 titleVa,
        UINT64 spanBytes,
        const D3D12_RESOURCE_DESC& plannedNativeDesc,
        DXGI_FORMAT originalScarlettFormat,
        bool explicitGpuTarget = true) noexcept
    {
        if (titleVa == 0ull || spanBytes == 0ull ||
            plannedNativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return 0ull;
        }
        const uint64_t id = nextCandidateId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            candidates_.emplace(id, Candidate{
                id, titleVa, spanBytes, plannedNativeDesc, originalScarlettFormat, explicitGpuTarget, false});
            return id;
        } catch (...) {
            return 0ull;
        }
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

    // Attempts to acquire a (heap, offset) placement in a shared PFN-overlap alias heap.
    // Caller MUST call either AttachPlacedMetadata(placed, outHeap) on success or
    // RecordRefused(outHeap) on CreatePlacedResource failure.
    [[nodiscard]] bool TryAcquirePlacement(
        ID3D12Device& device,
        uint64_t candidateId,
        const D3D12_RESOURCE_DESC& nativeDesc,
        DXGI_FORMAT originalScarlettFormat,
        const std::shared_ptr<ScarlettVramBudget>& budget,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes) noexcept
    {
        outHeap.Reset();
        outOffset = 0ull;
        outOwnBytes = 0ull;
        if (candidateId == 0ull || nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            return false;
        }

        UINT64 curMapGen = 0ull;
        if (!TryGetStableMappingGen(curMapGen) || curMapGen == 0ull) {
            return false;
        }

        // Fast path: O(1) hit when candidate is in a Layout already matching curMapGen.
        bool needColdPath = false;
        if (TryConsumePlannedPlace(candidateId, nativeDesc, curMapGen, outHeap, outOffset, outOwnBytes, needColdPath)) {
            return true;
        }
        if (!needColdPath) {
            return false;
        }

        // Cold path: serialize layout validation, incremental late placement, and builds.
        std::lock_guard<std::mutex> buildGuard(layoutBuildMutex_);

        if (!TryGetStableMappingGen(curMapGen) || curMapGen == 0ull) {
            return false;
        }
        RevalidateLayoutsOutsideLock(curMapGen);

        if (TryConsumePlannedPlace(candidateId, nativeDesc, curMapGen, outHeap, outOffset, outOwnBytes, needColdPath)) {
            return true;
        }
        if (!needColdPath) {
            return false;
        }

        // Check whether candidate belongs to an already-live layout's PFN pool:
        // pack incrementally into its existing heap (0 extra VRAM) or fall back to standalone.
        bool handledByExistingLayout = false;
        if (TryPlaceLateCandidateIntoExistingLayout(
                device, candidateId, nativeDesc, originalScarlettFormat, curMapGen,
                outHeap, outOffset, outOwnBytes, handledByExistingLayout)) {
            return true;
        }
        if (handledByExistingLayout) {
            return false;
        }

        return BuildComponentLayoutAndConsume(
            device, candidateId, nativeDesc, originalScarlettFormat, budget,
            outHeap, outOffset, outOwnBytes);
    }

    // Attaches the parent ID3D12Heap lifetime tag (which tracks live placed count
    // for zero-leak layout teardown) and aliased-pool marker tag to a placed ID3D12Resource.
    static bool AttachPlacedMetadata(ID3D12Resource* placed, ID3D12Heap* heap) noexcept
    {
        if (!placed || !heap) return false;
        std::weak_ptr<ScarlettAliasPoolHeap> ownerWeak;
        std::shared_ptr<LayoutLifetime> layoutLife;
        {
            IUnknown* raw = nullptr;
            UINT sz = sizeof(raw);
            if (SUCCEEDED(heap->GetPrivateData(kLiveHeapMetricGuid, &sz, &raw)) && raw && sz == sizeof(raw)) {
                Microsoft::WRL::ComPtr<IUnknown> hold;
                hold.Attach(raw);
                auto* const mtag = static_cast<LiveHeapMetricTag*>(raw);
                ownerWeak = mtag->OwnerWeak();
                layoutLife = mtag->LayoutLife();
            }
        }
        if (!ScarlettResource::MarkNativeAliasedPoolResource(placed)) {
            return false;
        }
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

    [[nodiscard]] Stats SnapshotStats() const noexcept
    {
        return Stats{
            layoutsBuilt_.load(std::memory_order_relaxed),
            placedCount_.load(std::memory_order_relaxed),
            latePlacedCount_.load(std::memory_order_relaxed),
            lateFallbackCount_.load(std::memory_order_relaxed),
            sameVaRejectedCount_.load(std::memory_order_relaxed),
            capRefusedCount_.load(std::memory_order_relaxed),
            unlikeCount_.load(std::memory_order_relaxed),
            refusedCount_.load(std::memory_order_relaxed),
            liveHeapCount_.load(std::memory_order_relaxed),
            liveHeapBytes_.load(std::memory_order_relaxed),
            lastLayoutMembers_.load(std::memory_order_relaxed),
            lastLayoutOwnBytes_.load(std::memory_order_relaxed),
            lastLayoutHeapBytes_.load(std::memory_order_relaxed),
            cumulativeOwnBytes_.load(std::memory_order_relaxed),
            cumulativeHeapBytes_.load(std::memory_order_relaxed),
        };
    }

private:
    static constexpr UINT64 kPlacementGranularity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;

    struct PfnRun {
        UINT64 firstPfn = 0ull;
        UINT64 endPfn = 0ull; // exclusive
    };

    struct LayoutLifetime {
        uint64_t layoutId = 0ull;
        std::atomic<uint64_t> livePlacedCount{0ull};
        std::atomic<uint64_t> pendingAttachCount{0ull};
    };

    struct Candidate {
        uint64_t id = 0ull;
        UINT64 titleVa = 0ull;
        UINT64 spanBytes = 0ull;
        D3D12_RESOURCE_DESC desc{};
        DXGI_FORMAT origScarlettFmt = DXGI_FORMAT_UNKNOWN;
        bool explicitGpuTarget = true;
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
        UINT64 mappingGen = 0ull;
        bool oneHeap = true;
        bool acceptsLatePlacements = true;
        std::shared_ptr<LayoutLifetime> lifetime;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> heaps;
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
        while (cur > 0ull && !a.compare_exchange_weak(cur, cur - 1ull, std::memory_order_acq_rel, std::memory_order_relaxed)) {}
    }

    // Tracks live resident ID3D12Heap count/bytes until final COM destruction.
    class LiveHeapMetricTag final : public IUnknown {
    public:
        LiveHeapMetricTag(
            std::weak_ptr<ScarlettAliasPoolHeap> owner,
            std::shared_ptr<LayoutLifetime> layoutLife,
            UINT64 bytes) noexcept
            : owner_(std::move(owner)), layoutLife_(std::move(layoutLife)), bytes_(bytes) {}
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
        bool armed_ = false;
    };

    // Attached to every placed ID3D12Resource so its parent ID3D12Heap stays alive
    // and its Layout drops immediately when the last placed resource is destroyed.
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
        return (d.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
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

    static void ExtractNormalizedPfnRuns(
        const std::vector<XMemCompatPhysicalLayoutSpan>& spans,
        const XMemCompatPhysicalAliasSlice& sl,
        std::vector<PfnRun>& outRuns)
    {
        outRuns.clear();
        outRuns.reserve(sl.spanCount);
        for (UINT32 si = 0u; si < sl.spanCount && (sl.firstSpan + si) < spans.size(); ++si) {
            const auto& sp = spans[sl.firstSpan + si];
            if (sp.firstPfn != 0ull && sp.bytes >= 4096ull) {
                const UINT64 pages4k = sp.bytes >> 12u;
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
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (testBatchFn_ != nullptr && testGenFn_ != nullptr) {
                outBatch = testBatchFn_;
                outGen = testGenFn_;
                return;
            }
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

    bool TryGetStableMappingGen(UINT64& outGen) const noexcept
    {
        outGen = 0ull;
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) return false;
        return genFn(&outGen) != FALSE && outGen != 0ull;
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
                // All queries are currently unmapped (0 physical spans).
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

    // Must be called under layoutBuildMutex_ and OUTSIDE mutex_.
    // Revalidates layouts per-member when global mappingGen bumps:
    // - Unchanged members keep their slots in-place (0 duplicate heaps).
    // - Only unconsumed slots whose own PFNs changed (or whose heap-overlapping partner
    //   remapped to different PFNs) are individually evicted to standalone fallback.
    void RevalidateLayoutsOutsideLock(UINT64 curMapGen) noexcept
    {
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) return;

        struct MemberSnap {
            size_t memberIdx = 0u;
            uint64_t candidateId = 0ull;
            XMemCompatPhysicalAliasQuery query{};
            uint64_t expectedLo = 0ull;
            uint64_t expectedHi = 0ull;
            size_t heapIndex = 0u;
            UINT64 from = 0ull;
            UINT64 to = 0ull;
            bool consumed = false;
        };
        struct LayoutSnap {
            uint64_t layoutId = 0ull;
            std::vector<MemberSnap> members;
        };

        try {
            std::vector<LayoutSnap> toCheck;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto& l : layouts_) {
                    if (l.mappingGen == curMapGen) continue;
                    LayoutSnap ls{};
                    ls.layoutId = l.layoutId;
                    ls.members.reserve(l.members.size());
                    for (size_t i = 0u; i < l.members.size(); ++i) {
                        const auto& m = l.members[i];
                        if (m.retired) continue;
                        ls.members.push_back(MemberSnap{
                            i, m.candidateId, m.query, m.pfnSigLo, m.pfnSigHi,
                            m.heapIndex, m.from, m.to, m.consumed});
                    }
                    if (!ls.members.empty()) {
                        toCheck.push_back(std::move(ls));
                    }
                }
            }
            if (toCheck.empty()) return;

            struct LayoutVerdict {
                uint64_t layoutId = 0ull;
                UINT64 obsGen = 0ull;
                bool queryFailed = false;
                bool disableLate = false;
                std::vector<uint64_t> evictCandidateIds;
                std::vector<size_t> retireMemberIndices;
            };
            std::vector<LayoutVerdict> verdicts;
            verdicts.reserve(toCheck.size());

            std::vector<XMemCompatPhysicalAliasQuery> queries;
            std::vector<XMemCompatPhysicalLayoutSpan> spans;
            std::vector<XMemCompatPhysicalAliasSlice> slices;
            std::vector<PfnRun> runs;

            for (const auto& ls : toCheck) {
                LayoutVerdict v{};
                v.layoutId = ls.layoutId;
                queries.clear();
                queries.reserve(ls.members.size());
                for (const auto& ms : ls.members) queries.push_back(ms.query);

                UINT64 obsGen = 0ull;
                if (!ExecuteLayoutBatch(batchFn, queries, spans, slices, obsGen)) {
                    v.queryFailed = true;
                    verdicts.push_back(std::move(v));
                    continue;
                }
                v.obsGen = obsGen;

                const size_t n = ls.members.size();
                std::vector<uint8_t> unchanged(n, 0u);
                std::vector<uint8_t> remapped(n, 0u);
                bool anyChanged = false;
                for (size_t i = 0u; i < n; ++i) {
                    ExtractNormalizedPfnRuns(spans, slices[i], runs);
                    if (!runs.empty()) {
                        uint64_t slo = 0ull, shi = 0ull;
                        HashPfnRuns(runs, slo, shi);
                        if (slo == ls.members[i].expectedLo && shi == ls.members[i].expectedHi) {
                            unchanged[i] = 1u;
                        } else {
                            remapped[i] = 1u;
                            anyChanged = true;
                            if (ls.members[i].consumed) v.disableLate = true;
                        }
                    } else {
                        anyChanged = true;
                    }
                }
                if (anyChanged) {
                    for (size_t i = 0u; i < n; ++i) {
                        if (ls.members[i].consumed) continue;
                        bool keep = (unchanged[i] != 0u);
                        if (keep) {
                            const auto& mi = ls.members[i];
                            for (size_t j = 0u; j < n; ++j) {
                                if (j == i || remapped[j] == 0u) continue;
                                const auto& mj = ls.members[j];
                                if (mj.heapIndex == mi.heapIndex &&
                                    mj.from < mi.to && mi.from < mj.to) {
                                    keep = false;
                                    break;
                                }
                            }
                        }
                        if (!keep) {
                            v.evictCandidateIds.push_back(ls.members[i].candidateId);
                            v.retireMemberIndices.push_back(ls.members[i].memberIdx);
                        }
                    }
                }
                verdicts.push_back(std::move(v));
            }

            std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> droppedHeaps;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (const auto& v : verdicts) {
                    for (auto it = layouts_.begin(); it != layouts_.end(); ++it) {
                        if (it->layoutId != v.layoutId) continue;
                        if (v.queryFailed) {
                            break;
                        }
                        if (v.disableLate) {
                            it->acceptsLatePlacements = false;
                        }
                        for (size_t idx : v.retireMemberIndices) {
                            if (idx < it->members.size() && !it->members[idx].consumed) {
                                it->members[idx].retired = true;
                            }
                        }
                        for (uint64_t cid : v.evictCandidateIds) {
                            it->places.erase(cid);
                        }
                        it->mappingGen = v.obsGen;

                        const bool coldAndDrained = IsLayoutDrainableLocked(*it);
                        for (uint64_t cid : v.evictCandidateIds) {
                            if (coldAndDrained) {
                                // Layout had 0 live placed resources and 0 surviving places:
                                // allow candidates to form a fresh layout on next use.
                                if (auto cit = candidates_.find(cid); cit != candidates_.end()) {
                                    cit->second.assignedToLayout = false;
                                }
                            } else {
                                // Live heap still pinned in VRAM: fall back evicted slot to
                                // standalone rather than building a duplicate overlapping heap.
                                candidates_.erase(cid);
                            }
                        }
                        if (coldAndDrained) {
                            CollectHeapsForDrop(*it, droppedHeaps);
                            layouts_.erase(it);
                        }
                        break;
                    }
                }
            }
            droppedHeaps.clear();
        } catch (...) {
        }
    }

    bool TryConsumePlannedPlace(
        uint64_t candidateId,
        const D3D12_RESOURCE_DESC& nativeDesc,
        UINT64 curMapGen,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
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
                if (it->mappingGen != curMapGen) {
                    outNeedColdPath = true;
                    return false;
                }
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
                if (IsLayoutDrainableLocked(*it)) {
                    CollectHeapsForDrop(*it, droppedHeaps);
                    layouts_.erase(it);
                }
                break;
            }
            if (!found) {
                outNeedColdPath = (candidates_.find(candidateId) != candidates_.end());
            }
        }
        droppedHeaps.clear();
        if (found) {
            if (descMatch) {
                placedCount_.fetch_add(1ull, std::memory_order_relaxed);
                return true;
            }
            unlikeCount_.fetch_add(1ull, std::memory_order_relaxed);
            return false;
        }
        return false;
    }

    // Must be called under layoutBuildMutex_ and OUTSIDE mutex_.
    // If seedCandidate shares any physical PFN with an existing live Layout, tries to pack
    // it directly into that existing Layout's ID3D12Heap (0 extra VRAM). Never allows a
    // second overlapping heap to be created for the same physical PFN pool.
    bool TryPlaceLateCandidateIntoExistingLayout(
        ID3D12Device& device,
        uint64_t seedCandidateId,
        const D3D12_RESOURCE_DESC& seedNativeDesc,
        DXGI_FORMAT seedOrigScarlettFmt,
        UINT64 curMapGen,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes,
        bool& outHandledByExistingLayout) noexcept
    {
        outHandledByExistingLayout = false;
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) return false;

        try {
            Candidate seed{};
            bool hasSeed = false;
            bool hasAnyLayout = false;
            bool vaConflictsWithCandidate = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                hasAnyLayout = !layouts_.empty();
                const auto cit = candidates_.find(seedCandidateId);
                if (cit == candidates_.end() || cit->second.assignedToLayout) return false;
                seed = cit->second;
                seed.desc = seedNativeDesc;
                seed.origScarlettFmt = seedOrigScarlettFmt;
                hasSeed = true;
                if (hasAnyLayout) {
                    for (const auto& [cid, other] : candidates_) {
                        if (cid != seedCandidateId &&
                            RangesOverlapU64(seed.titleVa, seed.spanBytes, other.titleVa, other.spanBytes) &&
                            (other.assignedToLayout || IsBetterVaPrimary(other, seed))) {
                            vaConflictsWithCandidate = true;
                            break;
                        }
                    }
                }
            }
            if (!hasSeed || !hasAnyLayout) return false;

            std::vector<XMemCompatPhysicalAliasQuery> singleQ{
                XMemCompatPhysicalAliasQuery{seed.titleVa, static_cast<SIZE_T>(seed.spanBytes)}};
            std::vector<XMemCompatPhysicalLayoutSpan> spans;
            std::vector<XMemCompatPhysicalAliasSlice> slices;
            UINT64 obsGen = 0ull;
            if (!ExecuteLayoutBatch(batchFn, singleQ, spans, slices, obsGen) || obsGen != curMapGen) {
                return false;
            }
            std::vector<PfnRun> seedRuns;
            ExtractNormalizedPfnRuns(spans, slices[0], seedRuns);
            if (seedRuns.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                outHandledByExistingLayout = true;
                return false;
            }

            // Query alloc info before acquiring mutex_.
            UINT64 sz = 0ull, al = kPlacementGranularity;
            const bool hasAllocInfo = QueryPlacedResourceAllocInfo(
                device, seedNativeDesc, seedOrigScarlettFmt, sz, al);
            uint64_t seedSigLo = 0ull, seedSigHi = 0ull;
            HashPfnRuns(seedRuns, seedSigLo, seedSigHi);

            std::lock_guard<std::mutex> lock(mutex_);
            size_t matchIdx = SIZE_MAX;
            size_t matchCount = 0u;
            for (size_t li = 0u; li < layouts_.size(); ++li) {
                if (HasPfnOverlap(seedRuns, layouts_[li].unionPfnRuns)) {
                    matchIdx = li;
                    ++matchCount;
                }
            }
            if (matchCount == 0u) {
                // Disjoint from all existing live layouts -> let BuildComponentLayoutAndConsume handle it.
                return false;
            }

            // Overlaps an existing live layout's PFNs: NEVER build a duplicate heap.
            outHandledByExistingLayout = true;
            if (matchCount > 1u || !hasAllocInfo || vaConflictsWithCandidate) {
                if (vaConflictsWithCandidate) sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                else lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                candidates_.erase(seedCandidateId);
                return false;
            }

            Layout& layout = layouts_[matchIdx];
            if (!layout.acceptsLatePlacements || layout.mappingGen != curMapGen) {
                lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                candidates_.erase(seedCandidateId);
                return false;
            }
            const size_t bucket = layout.oneHeap ? 0u : (IsRtOrDsTexture(seedNativeDesc) ? 0u : 1u);
            if (bucket >= layout.heaps.size() || !layout.heaps[bucket] ||
                al > layout.heapAligns[bucket] || sz > layout.heapSizes[bucket]) {
                lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                candidates_.erase(seedCandidateId);
                return false;
            }

            // Check VA disjointness & PFN overlap against all active members of this layout.
            std::vector<uint8_t> sharesMember(layout.members.size(), 0u);
            bool anyBucketOrLayoutShare = false;
            for (size_t j = 0u; j < layout.members.size(); ++j) {
                const auto& m = layout.members[j];
                if (m.retired) continue;
                if (RangesOverlapU64(seed.titleVa, seed.spanBytes, m.query.startTitleVa, m.query.totalBytes)) {
                    sameVaRejectedCount_.fetch_add(1ull, std::memory_order_relaxed);
                    candidates_.erase(seedCandidateId);
                    return false;
                }
                if (HasPfnOverlap(seedRuns, m.pfnRuns)) {
                    sharesMember[j] = 1u;
                    anyBucketOrLayoutShare = true;
                }
            }
            if (!anyBucketOrLayoutShare) {
                lateFallbackCount_.fetch_add(1ull, std::memory_order_relaxed);
                candidates_.erase(seedCandidateId);
                return false;
            }

            // Scan existing heap endpoints for a sound placement within layout.heapSizes[bucket].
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
                return false;
            }

            UINT64 verifyGen = 0ull;
            if (!genFn(&verifyGen) || verifyGen != curMapGen) {
                return false;
            }

            const UINT64 endOff = chosen + sz;
            LayoutMember nm{};
            nm.candidateId = seedCandidateId;
            nm.query = singleQ[0];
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
            outHeap = layout.heaps[bucket];
            outOffset = chosen;
            outOwnBytes = sz;
            placedCount_.fetch_add(1ull, std::memory_order_relaxed);
            latePlacedCount_.fetch_add(1ull, std::memory_order_relaxed);
            cumulativeOwnBytes_.fetch_add(sz, std::memory_order_relaxed);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool BuildComponentLayoutAndConsume(
        ID3D12Device& device,
        uint64_t seedCandidateId,
        const D3D12_RESOURCE_DESC& seedNativeDesc,
        DXGI_FORMAT seedOrigScarlettFmt,
        const std::shared_ptr<ScarlettVramBudget>& budget,
        Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap,
        UINT64& outOffset,
        UINT64& outOwnBytes) noexcept
    {
        PhysicalLayoutBatchFn batchFn = nullptr;
        StableMappingGenFn genFn = nullptr;
        ResolveXMemHooks(batchFn, genFn);
        if (!batchFn || !genFn) return false;

        try {
            std::vector<Candidate> snapshot;
            std::vector<PfnRun> existingLayoutUnionPfns;
            std::vector<std::pair<UINT64, UINT64>> existingLayoutVas;
            size_t seedIdx = SIZE_MAX;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                snapshot.reserve(candidates_.size());
                for (auto& [id, cand] : candidates_) {
                    if (cand.assignedToLayout) continue;
                    Candidate copy = cand;
                    if (id == seedCandidateId) {
                        copy.desc = seedNativeDesc;
                        copy.origScarlettFmt = seedOrigScarlettFmt;
                        seedIdx = snapshot.size();
                    }
                    snapshot.push_back(copy);
                }
                for (const auto& l : layouts_) {
                    MergePfnRunsInto(existingLayoutUnionPfns, l.unionPfnRuns);
                    for (const auto& m : l.members) {
                        if (!m.retired) {
                            existingLayoutVas.emplace_back(m.query.startTitleVa, static_cast<UINT64>(m.query.totalBytes));
                        }
                    }
                }
            }
            if (seedIdx == SIZE_MAX || snapshot.size() < 2u) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            const size_t nSnap = snapshot.size();
            // Exclude candidates overlapping any already-live layout VA first, then group
            // remaining overlapping-VA candidates into VA-overlap clusters and keep at most
            // ONE primary winner per cluster (RT/DS > larger span > higher candidateId).
            // Secondary same-VA format-alias views stay standalone committed.
            std::vector<uint8_t> sameVaConflict(nSnap, 0u);
            {
                if (!existingLayoutVas.empty()) {
                    for (size_t i = 0u; i < nSnap; ++i) {
                        for (const auto& [ev, es] : existingLayoutVas) {
                            if (RangesOverlapU64(snapshot[i].titleVa, snapshot[i].spanBytes, ev, es)) {
                                sameVaConflict[i] = 1u;
                                break;
                            }
                        }
                    }
                }
                std::vector<size_t> vaOrder;
                vaOrder.reserve(nSnap);
                for (size_t i = 0u; i < nSnap; ++i) {
                    if (sameVaConflict[i] == 0u) vaOrder.push_back(i);
                }
                std::sort(vaOrder.begin(), vaOrder.end(), [&](size_t a, size_t b) noexcept {
                    if (snapshot[a].titleVa != snapshot[b].titleVa) return snapshot[a].titleVa < snapshot[b].titleVa;
                    return snapshot[a].spanBytes > snapshot[b].spanBytes;
                });
                size_t clusterBegin = 0u;
                while (clusterBegin < vaOrder.size()) {
                    const size_t firstIdx = vaOrder[clusterBegin];
                    const UINT64 s0 = snapshot[firstIdx].titleVa;
                    const UINT64 len0 = snapshot[firstIdx].spanBytes;
                    UINT64 clusterMaxEnd = (s0 <= UINT64_MAX - len0) ? (s0 + len0) : UINT64_MAX;
                    size_t bestIdx = firstIdx;
                    size_t clusterEnd = clusterBegin + 1u;
                    while (clusterEnd < vaOrder.size()) {
                        const size_t idx = vaOrder[clusterEnd];
                        const UINT64 s = snapshot[idx].titleVa;
                        if (s >= clusterMaxEnd) break;
                        const UINT64 len = snapshot[idx].spanBytes;
                        const UINT64 e = (s <= UINT64_MAX - len) ? (s + len) : UINT64_MAX;
                        if (e > clusterMaxEnd) clusterMaxEnd = e;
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
            if (!ExecuteLayoutBatch(batchFn, queries, spans, slices, mapGen) || spans.empty()) {
                return false;
            }

            // Extract normalized PFN runs per eligible candidate; exclude VA-conflicting
            // candidates and any candidate whose PFNs overlap an already-live layout.
            std::vector<std::vector<PfnRun>> snapRuns(nSnap);
            struct TaggedPfnRun {
                UINT64 firstPfn = 0ull;
                UINT64 endPfn = 0ull;
                uint32_t snapIdx = 0u;
            };
            std::vector<TaggedPfnRun> runs;
            runs.reserve(spans.size());
            for (uint32_t i = 0u; i < static_cast<uint32_t>(nSnap); ++i) {
                if (sameVaConflict[i] != 0u) continue;
                ExtractNormalizedPfnRuns(spans, slices[i], snapRuns[i]);
                if (snapRuns[i].empty()) continue;
                if (!existingLayoutUnionPfns.empty() && HasPfnOverlap(snapRuns[i], existingLayoutUnionPfns)) {
                    snapRuns[i].clear();
                    continue;
                }
                for (const auto& r : snapRuns[i]) {
                    runs.push_back(TaggedPfnRun{r.firstPfn, r.endPfn, i});
                }
            }
            if (runs.empty() || snapRuns[seedIdx].empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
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
                            !RangesOverlapU64(snapshot[u].titleVa, snapshot[u].spanBytes,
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
            if (adj[seedIdx].empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            // Extract connected component of seedIdx.
            std::vector<uint32_t> compSnapIndices;
            std::vector<int32_t> snapToComp(nSnap, -1);
            std::queue<uint32_t> q;
            snapToComp[seedIdx] = 0;
            compSnapIndices.push_back(static_cast<uint32_t>(seedIdx));
            q.push(static_cast<uint32_t>(seedIdx));
            while (!q.empty()) {
                const uint32_t u = q.front();
                q.pop();
                for (uint32_t v : adj[u]) {
                    if (snapToComp[v] < 0) {
                        snapToComp[v] = static_cast<int32_t>(compSnapIndices.size());
                        compSnapIndices.push_back(v);
                        q.push(v);
                    }
                }
            }

            bool componentHasExplicitTarget = false;
            for (uint32_t sIdx : compSnapIndices) {
                if (snapshot[sIdx].explicitGpuTarget) {
                    componentHasExplicitTarget = true;
                    break;
                }
            }
            if (!componentHasExplicitTarget) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
            const bool oneHeap =
                SUCCEEDED(device.CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS, &opts, static_cast<UINT>(sizeof(opts)))) &&
                opts.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2;
            const size_t bucketCount = oneHeap ? 1u : 2u;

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
            nodes.reserve(compSnapIndices.size());
            std::vector<int32_t> snapToNode(nSnap, -1);
            for (uint32_t sIdx : compSnapIndices) {
                const auto& c = snapshot[sIdx];
                UINT64 sz = 0ull, al = kPlacementGranularity;
                if (!QueryPlacedResourceAllocInfo(device, c.desc, c.origScarlettFmt, sz, al)) {
                    continue;
                }
                const size_t bucket = oneHeap ? 0u : (IsRtOrDsTexture(c.desc) ? 0u : 1u);
                snapToNode[sIdx] = static_cast<int32_t>(nodes.size());
                nodes.push_back(PackNode{sIdx, c.id, c.titleVa, c.desc, sz, al, bucket});
            }

            const int32_t seedNode = snapToNode[seedIdx];
            if (seedNode < 0 || nodes.size() < 2u) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            const size_t m = nodes.size();
            std::vector<uint8_t> shares(m * m, 0u);
            bool seedHasOverlap = false;
            for (size_t a = 0u; a < m; ++a) {
                for (uint32_t nbSnap : adj[nodes[a].snapIdx]) {
                    const int32_t b = snapToNode[nbSnap];
                    if (b >= 0 && static_cast<size_t>(b) != a) {
                        shares[a * m + static_cast<size_t>(b)] = 1u;
                        if (static_cast<int32_t>(a) == seedNode) seedHasOverlap = true;
                    }
                }
            }
            if (!seedHasOverlap) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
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
                if (!foundSpot) return false;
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
                if (heapSz == 0ull || heapSz == UINT64_MAX) return false;
                bucketHeapSizes[b] = heapSz;
                bucketHeapAligns[b] = maxAlign;
                totalHeapBytes += heapSz;
            }
            if (totalHeapBytes == 0ull || totalHeapBytes >= totalOwnBytes) {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            // Hard global cap on total live alias-pool heap bytes.
            const UINT64 capBytes = maxLiveHeapBytes_.load(std::memory_order_relaxed);
            const UINT64 curLiveBytes = liveHeapBytes_.load(std::memory_order_acquire);
            if (capBytes > 0ull && (totalHeapBytes > capBytes || curLiveBytes > capBytes - totalHeapBytes)) {
                capRefusedCount_.fetch_add(1ull, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                return false;
            }

            // Re-verify mapping generation before committing D3D12 heaps.
            UINT64 verifyGen = 0ull;
            if (!genFn(&verifyGen) || verifyGen != mapGen) {
                return false;
            }

            if (budget && budget->WouldExceedUmaL1Ceiling(totalHeapBytes, /*isRtOrDs=*/true)) {
                budget->TriggerReclaimIfNeeded(totalHeapBytes);
            }

            const uint64_t newLayoutId = nextLayoutId_.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
            auto layoutLife = std::make_shared<LayoutLifetime>();
            layoutLife->layoutId = newLayoutId;

            const std::array<D3D12_HEAP_FLAGS, 2> flags = oneHeap
                ? std::array<D3D12_HEAP_FLAGS, 2>{D3D12_HEAP_FLAG_NONE, D3D12_HEAP_FLAG_NONE}
                : std::array<D3D12_HEAP_FLAGS, 2>{
                      D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES,
                      D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};

            std::vector<Microsoft::WRL::ComPtr<ID3D12Heap>> createdHeaps(bucketCount);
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
                    return false;
                }
                (void)heap->SetName(L"ScarlettAliasPoolHeap");
                if (budget && FAILED(ScarlettBackingBudgetTag::Attach(
                        heap.Get(), budget, hd.SizeInBytes, /*isL1=*/true))) {
                    return false;
                }
                Microsoft::WRL::ComPtr<LiveHeapMetricTag> mtag;
                mtag.Attach(new (std::nothrow) LiveHeapMetricTag(weak_from_this(), layoutLife, hd.SizeInBytes));
                if (!mtag || FAILED(heap->SetPrivateDataInterface(kLiveHeapMetricGuid, mtag.Get()))) {
                    return false;
                }
                mtag->Arm();
                createdHeaps[b] = std::move(heap);
            }

            const PackNode& seedPack = nodes[static_cast<size_t>(seedNode)];
            outHeap = createdHeaps[seedPack.bucket];
            outOffset = offsets[static_cast<size_t>(seedNode)];
            outOwnBytes = seedPack.size;
            if (!outHeap) return false;

            Layout layout{};
            layout.layoutId = newLayoutId;
            layout.mappingGen = mapGen;
            layout.oneHeap = oneHeap;
            layout.acceptsLatePlacements = true;
            layout.lifetime = std::move(layoutLife);
            layout.heaps = std::move(createdHeaps);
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

            {
                std::lock_guard<std::mutex> lock(mutex_);
                candidates_.erase(seedCandidateId);
                layout.lifetime->pendingAttachCount.fetch_add(1ull, std::memory_order_acq_rel);
                for (size_t a = 0u; a < m; ++a) {
                    if (static_cast<int32_t>(a) == seedNode) continue;
                    const uint64_t cid = nodes[a].candidateId;
                    const auto cit = candidates_.find(cid);
                    if (cit == candidates_.end() || cit->second.assignedToLayout) {
                        layout.members[a].retired = true;
                        continue;
                    }
                    cit->second.assignedToLayout = true;
                    layout.places.emplace(cid, Place{
                        nodes[a].bucket, offsets[a], nodes[a].size, nodes[a].desc});
                }
                layouts_.push_back(std::move(layout));
            }

            layoutsBuilt_.fetch_add(1ull, std::memory_order_relaxed);
            placedCount_.fetch_add(1ull, std::memory_order_relaxed);
            lastLayoutMembers_.store(static_cast<UINT64>(m), std::memory_order_relaxed);
            lastLayoutOwnBytes_.store(totalOwnBytes, std::memory_order_relaxed);
            lastLayoutHeapBytes_.store(totalHeapBytes, std::memory_order_relaxed);
            cumulativeOwnBytes_.fetch_add(totalOwnBytes, std::memory_order_relaxed);
            cumulativeHeapBytes_.fetch_add(totalHeapBytes, std::memory_order_relaxed);
            return true;
        } catch (...) {
            return false;
        }
    }

    std::atomic<uint64_t> nextCandidateId_{0ull};
    std::atomic<uint64_t> nextLayoutId_{0ull};
    std::atomic<UINT64> maxLiveHeapBytes_{kDefaultMaxLiveHeapBytes};
    mutable std::mutex mutex_;
    std::mutex layoutBuildMutex_;
    std::unordered_map<uint64_t, Candidate> candidates_;
    std::vector<Layout> layouts_;
    PhysicalLayoutBatchFn testBatchFn_ = nullptr;
    StableMappingGenFn testGenFn_ = nullptr;

    std::atomic<UINT64> layoutsBuilt_{0ull};
    std::atomic<UINT64> placedCount_{0ull};
    std::atomic<UINT64> latePlacedCount_{0ull};
    std::atomic<UINT64> lateFallbackCount_{0ull};
    std::atomic<UINT64> sameVaRejectedCount_{0ull};
    std::atomic<UINT64> capRefusedCount_{0ull};
    std::atomic<UINT64> unlikeCount_{0ull};
    std::atomic<UINT64> refusedCount_{0ull};
    std::atomic<UINT64> liveHeapCount_{0ull};
    std::atomic<UINT64> liveHeapBytes_{0ull};
    std::atomic<UINT64> lastLayoutMembers_{0ull};
    std::atomic<UINT64> lastLayoutOwnBytes_{0ull};
    std::atomic<UINT64> lastLayoutHeapBytes_{0ull};
    std::atomic<UINT64> cumulativeOwnBytes_{0ull};
    std::atomic<UINT64> cumulativeHeapBytes_{0ull};
};

} // namespace pc_compat
