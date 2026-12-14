#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include "../common/inline_flat_map.h"
#include "../common/pc_compat_hash.h"
#include "../common/phase_profile_clock.h"
#include "../common/srw_lock.h"
#include "descriptors/descriptor_seh.h"
#include "descriptors/stride_layout.h"
#include "descriptors/dirty_slot_tracker.h"
#include "descriptors/synthetic_descriptor.h"
#include "memory/resource_alias_manager.h"
#include "core/uma/uma_access_summary.h"
#include "core/uma/uma_budget_trim.h"
#include "scarlett_render_binding.h"
#include "scarlett_resource_proxy.h"
#include "view_reconcile/common.h"
#include "view_reconcile/format_tables.h"
#include "view_reconcile/desc_synthesis.h"
#include "view_reconcile/half_views_types.h"
#include "view_reconcile/half_views.h"
#include "view_reconcile/rtv.h"
#include "view_reconcile/dsv.h"
#include "view_reconcile/srv.h"
#include "view_reconcile/uav.h"
#include "scarlett_gpu_written_tracker.h"
#include "srv_backing/srv_backing_formats.h"
#include "translated/translated_depth_plane_blit.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pc_compat {

namespace translated_shader_cache { struct NativeSamplerUse; }

namespace hwrt {
struct NativeBlasGeometryView;
}

using hash::SplitMix64;

class ScarlettResourceAddressRegistry;
struct DescriptorBridgeTestAccess;
namespace d3d12_internal {
struct ScarlettDescriptorHeap;
namespace uma_refresh_detail { struct BindlessDeferredAccessPlan; }
}

inline constexpr GUID kScarlettClearRestoreCommonGuid{
    0x948ef3f1, 0x2078, 0x464d, {0xb1, 0x47, 0xa6, 0x0c, 0x11, 0x35, 0x4e, 0x33}};

namespace descriptor_bridge_detail {

struct NeutralTextureUpload;

inline std::atomic<uint64_t> g_bridgeHeapGeneration{1ull};

inline uint64_t HeapGeneration() noexcept
{
    return g_bridgeHeapGeneration.load(std::memory_order_acquire);
}

inline void NoteHeapChanged() noexcept
{
    g_bridgeHeapGeneration.fetch_add(1ull, std::memory_order_release);
}

constexpr UINT AvailableTableSpan(UINT first, UINT count, UINT capacity) noexcept
{
    return first < capacity ? (std::min)(count, capacity - first) : 0u;
}

constexpr bool TableResultCovers(UINT requested, UINT resolved, UINT required) noexcept
{
    return resolved != 0u && resolved <= requested && resolved >= required;
}

// The caller serializes the entries and owns any references removed from them.
template<class Entries, class IsIdle>
auto FindOldestIdleShadow(Entries& entries, IsIdle isIdle) noexcept
{
    auto oldest = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if ((oldest == entries.end() || it->second.lastUse < oldest->second.lastUse) &&
            isIdle(it->second)) {
            oldest = it;
        }
    }
    return oldest;
}

inline size_t BridgeThreadStripeSeed() noexcept
{
    static std::atomic<size_t> s_next{0u};
    static thread_local const size_t tlStripe = s_next.fetch_add(1u, std::memory_order_relaxed);
    return tlStripe;
}

struct BridgeDedupCounterShard {
    std::atomic<uint64_t> hits{0ull};
    uint8_t pad_[64u - sizeof(std::atomic<uint64_t>)]{};
};
static_assert(sizeof(BridgeDedupCounterShard) == 64u, "BridgeDedupCounterShard must span one cache line");

inline std::array<BridgeDedupCounterShard, 32u> g_bridgeSrvWriteDedupShards{};

inline void CountBridgeSrvWriteDedupHit() noexcept
{
    g_bridgeSrvWriteDedupShards[BridgeThreadStripeSeed() & (g_bridgeSrvWriteDedupShards.size() - 1u)]
        .hits.fetch_add(1ull, std::memory_order_relaxed);
}

inline uint64_t GetBridgeSrvWriteDedupHits() noexcept
{
    uint64_t total = 0ull;
    for (const auto& shard : g_bridgeSrvWriteDedupShards) {
        total += shard.hits.load(std::memory_order_relaxed);
    }
    return total;
}

// Distinguish destination-write reuse from immutable raw-content reuse and decode work.
enum class RawDescriptorWork : size_t {
    SrvStaged, SrvStageDedup, SrvSameBytesMiss, SrvHistoryReuse,
    SrvHistoryNew, MatHistoryHit, MatDecode, MatVisit, Count
};
struct RawDescriptorWorkShard {
    std::atomic<uint64_t> counts[static_cast<size_t>(RawDescriptorWork::Count)]{};
};
static_assert(sizeof(RawDescriptorWorkShard) == 64u);
inline std::array<RawDescriptorWorkShard, 32u> g_rawDescriptorWork{};
inline void CountRawDescriptorWork(RawDescriptorWork kind, uint64_t count = 1u) noexcept
{
    g_rawDescriptorWork[BridgeThreadStripeSeed() & (g_rawDescriptorWork.size() - 1u)]
        .counts[static_cast<size_t>(kind)].fetch_add(count, std::memory_order_relaxed);
}
inline auto GetRawDescriptorWork() noexcept
{
    std::array<uint64_t, static_cast<size_t>(RawDescriptorWork::Count)> totals{};
    for (const auto& shard : g_rawDescriptorWork) {
        for (size_t i = 0u; i < totals.size(); ++i) {
            totals[i] += shard.counts[i].load(std::memory_order_relaxed);
        }
    }
    return totals;
}

using pc_compat::SrwLock;

// Cache-line-striped native SRWLOCK so concurrent worker threads reading heap
// or clear-view tables do not bounce a single SRWLOCK cache line across cores.
// Uses explicit 64-byte stride padding (8-byte natural alignment) so embedding
// in standard-layout structs never triggers MSVC C4324.
template<size_t kStripeCount = 32u>
class StripedSrwLock {
public:
    static constexpr size_t kStripes = kStripeCount;
    static_assert((kStripes & (kStripes - 1u)) == 0u && kStripes > 0u);

    void lock() noexcept
    {
        for (size_t i = 0u; i < kStripes; ++i) {
            stripes_[i].m.lock();
        }
    }

    void unlock() noexcept
    {
        for (size_t i = kStripes; i > 0u; --i) {
            stripes_[i - 1u].m.unlock();
        }
    }

    bool try_lock() noexcept
    {
        for (size_t i = 0u; i < kStripes; ++i) {
            if (stripes_[i].m.try_lock()) continue;
            while (i != 0u) stripes_[--i].m.unlock();
            return false;
        }
        return true;
    }

    void lock_shared() noexcept
    {
        stripes_[BridgeThreadStripeSeed() & (kStripes - 1u)].m.lock_shared();
    }

    void unlock_shared() noexcept
    {
        stripes_[BridgeThreadStripeSeed() & (kStripes - 1u)].m.unlock_shared();
    }

private:
    struct Stripe {
        mutable SrwLock m{};
        uint8_t pad_[64u - sizeof(SrwLock)]{};
    };
    static_assert(sizeof(Stripe) == 64u, "StripedSrwLock::Stripe must span one cache line");

    std::array<Stripe, kStripes> stripes_{};
};

using StripedSharedMutex = StripedSrwLock<32u>;
using StripedHeapMutex = StripedSrwLock<8u>;

} // namespace descriptor_bridge_detail

// One bridge per desktop device. Keep it alive until the last wrapped heap is
// released. All writes and copies into bridge heaps go through this interface.
class ScarlettDescriptorBridge {
    template<class T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct Range {
        UINT64 base = 0;
        UINT increment = 0;
        UINT count = 0;

        UINT64 Bytes() const { return UINT64{increment} * count; }

        bool Valid() const
        {
            return base && increment && count &&
                   Bytes() - 1 <= (std::numeric_limits<UINT64>::max)() - base;
        }

        bool Index(UINT64 handle, UINT length, UINT& index) const
        {
            if (!count || !length || handle < base) {
                return false;
            }
            const UINT64 offset = handle - base;
            if (offset >= Bytes() || offset % increment) {
                return false;
            }
            index = static_cast<UINT>(offset / increment);
            return length <= count - index;
        }

        UINT64 At(UINT index) const { return base + UINT64{increment} * index; }

        bool Overlaps(const Range& other) const
        {
            if (!count || !other.count) {
                return false;
            }
            return base <= other.base ? other.base - base < Bytes() : base - other.base < other.Bytes();
        }

        bool Conflicts(const Range& other) const
        {
            return Overlaps(other) && (base != other.base || increment != other.increment);
        }
    };

    struct ClearMetadata {
        static constexpr uint8_t kClearRestoreUnknown = 0u;
        static constexpr uint8_t kClearRestoreFalse = 1u;
        static constexpr uint8_t kClearRestoreTrue = 2u;

        ComPtr<ID3D12Resource> resource;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        // Logical (title) view/resource format before desktop surrogate
        // reconciliation, e.g. R9G9B9E5_SHAREDEXP when format is its FP16 or
        // R11G11B10_FLOAT surrogate. Falls back to format when no distinct
        // logical format was recorded at the fill point.
        DXGI_FORMAT logicalFormat = DXGI_FORMAT_UNKNOWN;
        UINT mip = 0;
        UINT plane = 0;
        D3D12_DSV_FLAGS depthFlags = D3D12_DSV_FLAG_NONE;
        UINT firstArraySlice = 0;
        UINT arraySize = 1;
        uint8_t clearRestoreCommon = kClearRestoreUnknown;
        // Deferred lazy view state (F1): populated when RTV/DSV is created on an
        // unmaterialized ScarlettResource so 0 VRAM is committed until first render/clear.
        std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
        D3D12_RENDER_TARGET_VIEW_DESC lazyRtvDesc{};
        D3D12_DEPTH_STENCIL_VIEW_DESC lazyDsvDesc{};
        bool hasLazyDesc = false;
        bool lazyMaterialized = true;
    };

    struct LazyUavSlot {
        std::shared_ptr<ScarlettResourceLazyHandle> resourceHandle;
        std::shared_ptr<ScarlettResourceLazyHandle> counterHandle;
        ComPtr<ID3D12Resource> eagerCounter;
        D3D12_UNORDERED_ACCESS_VIEW_DESC rawDesc{};
        bool hasRawDesc = false;

        bool Matches(const LazyUavSlot& other) const noexcept
        {
            return resourceHandle == other.resourceHandle && counterHandle == other.counterHandle &&
                eagerCounter.Get() == other.eagerCounter.Get() && hasRawDesc == other.hasRawDesc &&
                (!hasRawDesc || std::memcmp(&rawDesc, &other.rawDesc, sizeof(rawDesc)) == 0);
        }
    };

    struct LazySrvSlot {
        std::shared_ptr<ScarlettResourceLazyHandle> resourceHandle;
        D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
        bool hasRawDesc = false;

        bool Matches(const LazySrvSlot& other) const noexcept
        {
            return resourceHandle == other.resourceHandle && hasRawDesc == other.hasRawDesc &&
                (!hasRawDesc || std::memcmp(&rawDesc, &other.rawDesc, sizeof(rawDesc)) == 0);
        }
    };

public:
    // Immutable CBV snapshot: the allocation's lifetime is independent of the CPU descriptor slot.
    struct CbvSnapshot {
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
        std::shared_ptr<const void> backing;
    };
    using CbvSnapshotPtr = std::shared_ptr<const CbvSnapshot>;

private:
    struct CachedTitleVaSlot {
        mutable std::atomic<uint64_t> value{0ull};
        CachedTitleVaSlot() noexcept = default;
        CachedTitleVaSlot(const CachedTitleVaSlot&) noexcept : value(0ull) {}
        CachedTitleVaSlot& operator=(const CachedTitleVaSlot&) noexcept
        {
            value.store(0ull, std::memory_order_relaxed);
            return *this;
        }
    };

    struct BufferViewProjection {
        // A texture can carry its guest base for CPU access summaries with both tokens zero.
        UINT64 titleVa;
        UINT64 token;
        UINT64 counterToken;
        bool operator==(const BufferViewProjection&) const noexcept = default;
    };

    static UINT64 TextureViewTitleAddress(const ScarlettResource* resource) noexcept
    {
        if (!resource) return 0ull;
        const auto dimension = resource->ScarlettDesc().Dimension;
        return dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN || dimension == D3D12_RESOURCE_DIMENSION_BUFFER
            ? 0ull : resource->TitleAddress();
    }

    struct MirrorViewRecord;

public:
    struct UmaBackingSpan {
        UINT64 begin;
        UINT64 end;
        // Static sparse pieces can share a resource and can be larger than any one view.
        // This flag invalidates new bindings without releasing ownership held by a GPU lease.
        std::shared_ptr<const std::atomic<bool>> retired;

        static UmaBackingSpan FromBytes(UINT64 begin, UINT64 bytes) noexcept
        {
            return begin >= 0x10000ull && bytes != 0ull && bytes <= UINT64_MAX - begin
                ? UmaBackingSpan{begin, begin + bytes, {}}
                : UmaBackingSpan{};
        }

        bool IsRetired() const noexcept
        {
            return retired && retired->load(std::memory_order_acquire);
        }

        bool operator==(const UmaBackingSpan&) const noexcept = default;
    };

private:
    struct NativeView {
        CbvSnapshotPtr cbvSnapshot;
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        ComPtr<ID3D12Resource> viewAddressSource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        std::array<uint8_t, 64> bytes{};
        std::array<uint8_t, 32> mirrorTokenBytes{};
        uint64_t mirrorTokenSig = 0ull;
        uint64_t mirrorRecordEvictEpoch = 0ull;
        uint64_t key = 0;
        UINT64 cbvTitleAddr = 0ull;
        UINT cbvTitleSize = 0u;
        uint64_t cbvContentHash = 0ull;
        uint64_t viewAddressSourceOffset = UINT64_MAX;
        BufferViewProjection projection{};
        CachedTitleVaSlot cachedTitleVa{};
        UmaBackingSpan umaBacking{};
        bool unordered = false;
        bool isBindlessUmaCandidate = false;
        bool hasMirrorToken = false;
    };

    struct NativeViewStripe {
        std::recursive_mutex mutex;
        std::unordered_map<UINT, std::shared_ptr<const NativeView>> views;
        std::vector<UINT> titleCbvSlots;
        std::vector<UINT> bufferSrvSlots;
        uint32_t bufferSrvCount = 0u; // Protected by mutex; the heap mask publishes nonempty stripes.
        std::atomic<uint32_t> cbvSnapshotCount{0u};
        std::atomic<uint32_t> titleCbvCount{0u};
    };

    static constexpr UINT kNativeViewStripeCount = 512u;

    static bool IsDirectTextureView(const NativeView* view) noexcept
    {
        if (!view || !view->resource || view->cbvSnapshot) return false;
        // A null descriptor argument selects the resource's default view.
        // Keep those references too, even when the stored dimension is UNKNOWN.
        return view->unordered ? view->uav.ViewDimension != D3D12_UAV_DIMENSION_BUFFER :
            view->srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER &&
            view->srv.ViewDimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    }

    static bool IsDirectBufferSrvView(const NativeView& view) noexcept
    {
        return !view.unordered &&
               view.resource != nullptr &&
               view.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    }

    static bool SameBindlessBufferRange(const D3D12_SHADER_RESOURCE_VIEW_DESC& a,
                                       const D3D12_SHADER_RESOURCE_VIEW_DESC& b) noexcept
    {
        return a.Format == b.Format && a.Buffer.FirstElement == b.Buffer.FirstElement &&
            a.Buffer.NumElements == b.Buffer.NumElements &&
            a.Buffer.StructureByteStride == b.Buffer.StructureByteStride && a.Buffer.Flags == b.Buffer.Flags;
    }

public:
    struct BufferProjectionRange {
        UINT64 titleVa = 0ull;
        UINT64 token = 0ull;
        UINT64 spanBytes = 0ull;

        bool operator==(const BufferProjectionRange&) const noexcept = default;
    };

    struct DirectBufferSrvEntry {
        UINT slot = 0u;
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        BufferProjectionRange projection{};
    };

    // Lifetime of one visible heap's binding structure, shared by producers
    // recording on different threads. Plans hold weak range references only.
    struct BindlessDirectBufferState {
        BindlessDirectBufferState() noexcept;
        const uint64_t identity;
        std::atomic<uint64_t> structureEpoch{1ull};
        mutable SrwLock planMutex;
        mutable std::shared_ptr<const d3d12_internal::uma_refresh_detail::BindlessDeferredAccessPlan> plan;
    };

    static constexpr uint32_t kCpuMirrorTokenMagic = 0x53434D54u; // "SCMT"
    static constexpr uint32_t kPendingRawRecordFlag = 0x80000000u;
    static constexpr uint32_t kSamplerMirrorTokenMagic = 0x534D5054u; // "SMPT"

    enum CpuMirrorTokenKind : uint8_t {
        kCpuMirrorKindNone = 0u,
        kCpuMirrorKindCbv = 1u,
        kCpuMirrorKindSrv = 2u,
        kCpuMirrorKindUav = 3u,
        kCpuMirrorKindLazySrv = 4u,
        kCpuMirrorKindLazyUav = 5u,
        kCpuMirrorKindDeferredUmaTex = 6u,
    };

    struct DeferredUmaTexMirrorDesc {
        UINT64 titleAddr = 0ull;
        UINT64 backingBytes = 0ull;
        D3D12_RESOURCE_DESC scarlettDesc{};
        DXGI_FORMAT createFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT viewFmt = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_DIMENSION expectedDim = D3D12_RESOURCE_DIMENSION_UNKNOWN;
        D3D12_SRV_DIMENSION viewDim = D3D12_SRV_DIMENSION_UNKNOWN;
        UINT width = 0u;
        UINT height = 0u;
        UINT16 depthOrArray = 1u;
        UINT16 mipLevels = 1u;
        UINT mostDetailedMip = 0u;
        UINT srvMipLevels = 1u;
        UINT minResidentMip = 0u;
        float minLodClamp = 0.0f;
        UINT shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    };

    using DeferredUmaTexMaterializeFn = HRESULT (*)(
        void* context,
        const DeferredUmaTexMirrorDesc& desc,
        bool allowCreate,
        ComPtr<ID3D12Resource>& outResource,
        D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) noexcept;

    struct CpuMirrorToken {
        uint32_t magic;
        uint32_t kindAndGen;
        union {
            struct {
                uint64_t gpuVa;
                uint32_t alignedSize;
                uint32_t titleSize;
                uint64_t titleAddr;
            } cbv;
            struct {
                uint32_t recordId;
                uint32_t encodedStride;
                uint64_t contentHash;
                uint64_t reserved;
            } view;
        };
    };
    static_assert(sizeof(CpuMirrorToken) == 32u);
    static_assert(std::is_trivially_copyable_v<CpuMirrorToken>);

    struct SamplerMirrorToken {
        uint32_t magic;
        uint32_t generation;
        uint32_t recordId;
        uint32_t hash32;
    };
    static_assert(sizeof(SamplerMirrorToken) == 16u);
    static_assert(std::is_trivially_copyable_v<SamplerMirrorToken>);

    struct UavShadowEntry {
        ComPtr<ID3D12Resource> shadowResource;
        ComPtr<ID3D12Resource> sourceNativeResource;
        DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT shadowFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT shadowViewFormat = DXGI_FORMAT_UNKNOWN;
        UINT subresource = 0u;
        UINT shadowSubresource = 0u;
        UINT arraySliceCount = 1u;
        UINT plane = 0u;
        bool isDepthStencil = false;
        UINT64 srcByteOffset = 0ull;
        UINT64 copyByteSize = 0ull;
        bool readOnly = false;
        bool rawTwin = false;
        BufferViewProjection projection{};
    };

    static UavShadowEntry BuildBufferRangeShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        UINT64 srcByteOffset,
        UINT64 copyByteSize,
        bool readOnly, BufferViewProjection projection = {}) noexcept
    {
        UavShadowEntry entry{};
        entry.shadowResource = std::move(shadowResource);
        entry.sourceNativeResource = sourceNativeResource;
        entry.srcByteOffset = srcByteOffset;
        entry.copyByteSize = copyByteSize;
        entry.readOnly = readOnly;
        entry.projection = projection;
        return entry;
    }

    static void SetRawTwinShadowProjection(
        UavShadowEntry& rawTwin, const UavShadowEntry& primaryShadow, BufferViewProjection projection) noexcept
    {
        if (rawTwin.shadowResource && rawTwin.sourceNativeResource.Get() != primaryShadow.shadowResource.Get()) {
            rawTwin.projection = projection;
        }
    }

    static UavShadowEntry BuildTextureOrBufferUavShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        const D3D12_RESOURCE_DESC& srcDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* origUavDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc) noexcept
    {
        return BuildUavShadowEntry(
            std::move(shadowResource), sourceNativeResource, srcDesc, origUavDesc, shadowUavDesc);
    }

    bool AcquireUnalignedRawBufferShadow(ID3D12Resource* srcRes,
                                         UINT64 startBytes,
                                         UINT64 spanBytes,
                                         bool allowUav,
                                         ComPtr<ID3D12Resource>& outShadow) const noexcept;

    memory::UnalignedRawShadowCache::PoolStats SnapshotUnalignedRawShadowStats() const noexcept {
        return unalignedRawShadows_.SnapshotStats();
    }

    HRESULT WriteShadowedUnorderedAccessView(D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                             UavShadowEntry shadowEntry,
                                             ID3D12Resource* counter,
                                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                             UINT encodedStrideOverride = 0u);

    struct PendingRawWriteRequest {
        uint8_t resBytes[56]{};
        uint8_t viewBytes[64]{};
        uint8_t resLen = 0u;
        uint8_t viewLen = 0u;
        bool isUav = false;
        SIZE_T destination = 0u;
    };

    struct PendingRawMaterializeResult {
        bool ok = false;
        bool isNull = false;
        bool isDeferredUmaTex = false;
        bool useDefaultDesc = false;
        bool isUav = false;
        bool skipReconcileForTrustedBuffer = false;
        bool hasNativeResourceDesc = false;
        bool resourceIsNativeUnwrapped = false;
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        D3D12_RESOURCE_DESC nativeResourceDesc{};
        DeferredUmaTexMirrorDesc deferredUmaTex{};
        UINT encodedStride = 0u;
        UINT64 umaFallbackBufTitleVa = 0ull;
        UmaBackingSpan umaBacking{};
        UINT64 knownTitleVa = 0ull;
        UINT64 projectionToken = 0ull;
        UINT64 counterProjectionToken = 0ull;
        CpuMirrorToken resolvedMirrorToken{};
        UavShadowEntry uavShadow{};

        BufferViewProjection Projection() const noexcept
        {
            return {knownTitleVa, projectionToken, counterProjectionToken};
        }

        UmaBackingSpan UmaBackingForPublish() const noexcept
        {
            return umaBacking.begin < umaBacking.end
                ? umaBacking
                : UmaBackingSpan::FromBytes(umaFallbackBufTitleVa, 1u);
        }
    };

    HRESULT WriteDecodedBufferView(
        const PendingRawMaterializeResult& result, D3D12_CPU_DESCRIPTOR_HANDLE dest);

    using PendingRawMaterializeFn = bool (*)(
        void* context,
        const PendingRawWriteRequest& request,
        bool commitToDestination,
        PendingRawMaterializeResult& outResult) noexcept;

    using BindlessBufferUmaFilterFn = bool (*)(
        void* context,
        ID3D12Resource* resource) noexcept;

    static constexpr bool IsPendingRawToken(const CpuMirrorToken& tok) noexcept
    {
        if (tok.magic != kCpuMirrorTokenMagic ||
            UnpackGen(tok.kindAndGen) == 0u) {
            return false;
        }
        const uint8_t kind = UnpackKind(tok.kindAndGen);
        return (kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav) &&
            (tok.view.recordId & kPendingRawRecordFlag) != 0u;
    }

    static bool IsValidCbvMirrorToken(const CpuMirrorToken& tok) noexcept
    {
        return tok.magic == kCpuMirrorTokenMagic &&
            UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
            UnpackGen(tok.kindAndGen) == CbvTokenCheck(tok);
    }

    // Direct Desktop CBVs carry only the GPU VA and descriptor extent.
    // A staged UMA view has an additional, often shorter, title extent.
    // Its alignment padding must never satisfy a native shader read.
    static bool CbvMirrorCovers(const CpuMirrorToken& tok, UINT bytes) noexcept
    {
        if (!IsValidCbvMirrorToken(tok) ||
            !IsValidCbvDesc({tok.cbv.gpuVa,tok.cbv.alignedSize}) ||
            bytes>tok.cbv.alignedSize) return false;
        if (!tok.cbv.titleAddr) return !tok.cbv.titleSize;
        return tok.cbv.titleSize && bytes<=tok.cbv.titleSize &&
               tok.cbv.titleAddr<=UINT64_MAX-tok.cbv.titleSize;
    }

    void InspectCpuMirrorSrv(const CpuMirrorToken& token,
                             D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                             ComPtr<ID3D12Resource>& resource,
                             UINT64* outTitleVa = nullptr) const noexcept;

    enum class UavMirrorInspection : uint8_t { Unresolved, Resource, TypedNull };

    UavMirrorInspection InspectCpuMirrorUav(const CpuMirrorToken& token,
        D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, ComPtr<ID3D12Resource>& resource,
        bool* mayHaveCounter = nullptr) const noexcept;
    UavMirrorInspection InspectStagedGpuUav(UINT64 titleGpuHandle, ID3D12DescriptorHeap* visibleHeap,
        D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, ComPtr<ID3D12Resource>& resource,
        UINT* encodedStride = nullptr) const noexcept;

    // Inspect the logical buffer range of an already published mirror record.
    bool TryInspectCpuMirrorBufferProjection(const CpuMirrorToken& token, UINT64& outTitleVa,
        UINT64& outProjectionToken, UINT64& outSpanBytes) const noexcept;

    // Fast buffer-only inspection for UMA buffer refresh paths. Never triggers
    // synchronous texture materialization or deferred texture locks, and never
    // AddRefs non-buffer resources.
    enum class BufferSrvInspectStatus : uint8_t {
        NotBuffer = 0u,
        ResolvedBuffer = 1u,
        UnresolvedLazy = 2u,
    };

    BufferSrvInspectStatus InspectCpuMirrorBufferSrvEx(const CpuMirrorToken& token,
                                                       D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                                       ComPtr<ID3D12Resource>& resource,
        std::weak_ptr<const void>* outCacheLifetime = nullptr,
        BufferProjectionRange* outProjection = nullptr) const noexcept;

    class VerifiedMirrorRecord final {
    public:
        VerifiedMirrorRecord() noexcept = default;
        explicit operator bool() const noexcept { return static_cast<bool>(record_); }
        void Reset() noexcept { record_.reset(); }

    private:
        friend class ScarlettDescriptorBridge;
        explicit VerifiedMirrorRecord(std::shared_ptr<const MirrorViewRecord> record) noexcept
            : record_(std::move(record)) {}
        std::shared_ptr<const MirrorViewRecord> record_;
    };

    struct VerifiedMirrorViewFacts {
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        UINT64 projectedTitleVa = 0ull;
        UINT64 projectionToken = 0ull;
        UINT64 projectedSpanBytes = 0ull;
        bool isUav = false;
        bool hasProjection = false;
    };

    // Revalidates a cached SRV token under the CpuMirrorRecordStore shard lock (recordId,
    // generation, kind, contentHash, encodedStride, and !umaBacking.IsRetired()) and returns
    // a strong ComPtr<ID3D12Resource> + ViewDimension without ever dereferencing expectedRawRes.
    [[nodiscard]] bool TryRevalidateCpuMirrorSrvResource(
        const CpuMirrorToken& token,
        const ID3D12Resource* expectedRawRes,
        D3D12_SRV_DIMENSION& outViewDimension,
        ComPtr<ID3D12Resource>& outResource,
        UINT64* outTitleVa = nullptr) const noexcept;

    // Single-lookup, single-projection view + buffer-projection inspection for same-parse
    // consumers (e.g. ResolveTableViewTitleVaFromHandle). Consumes preVerified when non-empty.
    [[nodiscard]] bool InspectCpuMirrorViewFacts(
        const CpuMirrorToken& token,
        VerifiedMirrorViewFacts& outFacts,
        const VerifiedMirrorRecord* preVerified = nullptr) const noexcept;

    using CbvRestageFn = HRESULT (*)(void* context, UINT64 titleAddr, UINT titleSizeBytes,
                                     D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc, CbvSnapshotPtr& outSnapshot) noexcept;
    using QueryWriteWatchFn = BOOL (WINAPI*)(PVOID baseAddr, SIZE_T regionSize, PVOID* outAddrs,
                                             ULONG_PTR* inOutCount, LPDWORD outGranularity, BOOL reset);
    using HasWriteWatchFn = BOOL (WINAPI*)(LPCVOID addr, SIZE_T size);

    static uint64_t HashCbvTitleBytes(
        UINT64 titleAddr, UINT titleSize, bool* outUsedAlias = nullptr) noexcept;
    static uint64_t HashCbvCpuBytesDirect(
        UINT64 titleAddr, UINT64 cpuAddr, UINT titleSize) noexcept;
    static D3D12_SHADER_RESOURCE_VIEW_DESC MakeNullDeferredTexSrvDesc(
        const DeferredUmaTexMirrorDesc& d) noexcept;

    struct CpuMirrorStats {
        UINT64 tableSyncs = 0;
        UINT64 cbvMirrored = 0;
        UINT64 srvMirrored = 0;
        UINT64 uavMirrored = 0;
        UINT64 lazyMirrored = 0;
        UINT64 nullSlots = 0;
        UINT64 bindlessPages = 0;
        UINT64 bindlessSlots = 0;
        UINT64 writeWatchActive = 0;
        UINT64 resolveOom = 0;
        UINT64 resolveInv = 0;
        UINT64 resolveDirectInPlace = 0;
        UINT64 resolveDynLease = 0;
        UINT64 srvTableReuseCandidates = 0;
        UINT64 srvTableReuseHits = 0;
        UINT64 pendingSrvTableCandidates = 0;
        UINT64 pendingSrvTableReuseHits = 0;
        UINT64 tableMutGenReuseHits = 0;
        UINT64 shardInvReuseHits = 0;
        UINT64 fastNotBufferSkips = 0;
        UINT64 touchedHeapSyncSkips = 0;
        UINT64 bgTexUpgradeDrains = 0;
        UINT64 drawTableSizeAnomalies = 0;
        UINT64 drawTableMismatchRebuilds = 0;
        UINT64 fastReuseAttempts = 0;
        UINT64 fastReuseCbvHits = 0;
        UINT64 fastReuseTokenCmpHits = 0;
        UINT64 fastReuseProbeAttempts = 0;
        UINT64 fastReuseProbeRoHits = 0;
        UINT64 fastReuseTokenCmpNoBufferRejects = 0;
        UINT64 fastReuseMissNoSrcWay = 0;
        UINT64 fastReuseMissNotEligible = 0;
        UINT64 fastReuseMissHasTitleCbv = 0;
        UINT64 fastReuseMissCbvChanged = 0;
        UINT64 fastReuseMissMutGen = 0;
        UINT64 fastReuseMissTokenMismatch = 0;
        UINT64 fastReuseMissRoUnarmed = 0;
        UINT64 fastReuseMissRoGeom = 0;
        UINT64 fastReuseMissRoBlockVer = 0;
        UINT64 fastReuseMissRoXmem = 0;
        UINT64 fastReuseMissRoPageFault = 0;
        UINT64 fastReuseMissEpoch = 0;
        UINT64 fastReuseMissRangeOrFlags = 0;
        UINT64 fastReuseMissLeaseRetired = 0;
        UINT64 fastReusePublishRoUnarmed = 0;
        UINT64 fastReusePublishHasTitleCbv = 0;
        UINT64 fastReuseBackfillUpgrades = 0;
        UINT64 fastReuseSelfTicks = 0;
        UINT64 bindingPlanHits = 0;
        UINT64 bindingPlanCbvPatchHits = 0;
        UINT64 bindingPlanMisses = 0;
        UINT64 bindingPlanPublishes = 0;
        UINT64 accessSummaryBuilt = 0;
        UINT64 accessSummaryReused = 0;
        UINT64 uavShadowRetainFailures = 0;
        UINT64 poolPressureDrains = 0;
        UINT64 profUdSetupTicks = 0;
        UINT64 profUdSyncTicks = 0;
        UINT64 profUdSyncDirTicks = 0;
        UINT64 profUdSyncCbvTicks = 0;
        UINT64 profUdSyncMatTicks = 0;
        UINT64 profUdSyncPendTicks = 0;
        UINT64 profUdSyncDefTexTicks = 0;
        UINT64 profUdCopyTicks = 0;
        UINT64 profUdPopOtherTicks = 0;
        UINT64 profUdCopyRuns = 0;
        UINT64 profUdStripeLocks = 0;
        UINT64 profUdSyncCalls = 0;
        UINT64 profUdSyncDirCalls = 0;
        UINT64 profUdSyncCbvCalls = 0;
        UINT64 profUdSyncMatCalls = 0;
    };

    static UINT ResolveDynamicSlotCount(UINT translatedCap, UINT titleCount) noexcept;

    static UINT EncodeBufferStride(DXGI_FORMAT format, UINT structuredStride, bool raw) noexcept;
    static UINT EncodeBufferSrvStride(DXGI_FORMAT format, UINT structuredStride, bool raw) noexcept
    {
        const auto stride = EncodeBufferStride(format, structuredStride, raw);
        return !raw && !structuredStride && stride ? stride | stride_layout::typedSrv : stride;
    }
    // Only tag the final native descriptor. A guest typed view may be
    // materialized as RAW for an offset or an incompatible element stride.
    // Only ordinary single-plane color views have a direct image-store
    // ABI. Keep the list positive so an unknown format never becomes FLOAT.
    static constexpr UINT EncodeTextureUavStride(const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
    {
        if (desc.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D || desc.Texture2D.PlaneSlice) return 0u;
        const auto format = desc.Format;
        if (IsTypelessResourceFormat(format) || IsDepthStencilDxgiFormat(format) ||
            format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return 0u;
        UINT tag = stride_layout::texture2D | stride_layout::textureUav;
        switch (GetDxgiTypelessFamily(format)) {
        case DXGI_FORMAT_R32_TYPELESS:
            tag |= stride_layout::textureR32;
            break;
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            break;
        default:
            if (format != DXGI_FORMAT_R11G11B10_FLOAT) return 0u;
        }
        using Kind = srv_backing::IntegerFormatKind;
        const auto kind = srv_backing::ClassifyIntegerUmaSrvFormat(format);
        return tag | (kind == Kind::Uint ? stride_layout::textureUint :
                      kind == Kind::Sint ? stride_layout::textureSint : 0u);
    }
    static UINT EncodeBufferUavStride(const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
                                      UINT preserved = 0) noexcept
    {
        if (desc.ViewDimension!=D3D12_UAV_DIMENSION_BUFFER) return 0u;
        const bool raw=(desc.Buffer.Flags&D3D12_BUFFER_UAV_FLAG_RAW)!=0;
        const UINT stride=EncodeBufferStride(desc.Format,desc.Buffer.StructureByteStride,raw);
        if (preserved && preserved!=stride) return preserved;
        return !raw && !desc.Buffer.StructureByteStride && !desc.Buffer.CounterOffsetInBytes &&
               desc.Format!=DXGI_FORMAT_UNKNOWN && stride_layout::ElementBytes(stride)
            ? stride|stride_layout::typedUav : stride;
    }

    struct Alias {
        UINT64 base = 0;
        UINT increment = 0;
    };

    struct HeapOptions {
        // The caller supplies observed Xbox ranges and keeps any CPU backing
        // alive. CPU aliases are slot addresses unless mirroring is enabled.
        Alias xboxCpu;
        Alias xboxGpu;
        // Opt in to a GPU-visible prefix after full-size creation fails.
        // Zero permits full-size CPU storage only in that case.
        UINT visiblePrefixOnFailure = 0;
        bool allowCpuOnlyFallback = false;
        // Copy native staging bytes to the external CPU backing for explicit
        // writes and copies. The caller owns the backing and its lifetime.
        bool mirrorXboxCpu = false;
    };

    class DynamicTableLease;
    struct RetainedFrameTables;

    struct TableMutationStamp {
        uint64_t lo = 0ull;
        uint64_t hi = 0ull;
        bool operator==(const TableMutationStamp&) const noexcept = default;
    };

    struct RoBlockSecEpoch {
        uint64_t expectedSum = 0ull;
        uint64_t mappingGen = 0ull;
        uint32_t slotId = 0u;
        uint32_t firstChunk = 0u;
        uint32_t chunkCount = 0u;
    };

    enum RoProofFailReason : uint8_t {
        kRoFailNone = 0u,
        kRoFailUnarmed = 1u,
        kRoFailGeom = 2u,
        kRoFailBlockVer = 3u,
        kRoFailXmem = 4u,
        kRoFailPageFault = 5u,
    };

    struct RangeRoProof {
        uint64_t disarmEpoch = 0ull;
        uint64_t xmemGen = 0ull;
        uint64_t block0Ver = 0ull;
        uint64_t block1Ver = 0ull;
        uint64_t block0Epoch = 0ull;
        uint64_t block1Epoch = 0ull;
        uint64_t block0Page = 0ull;
        uint64_t block0PeerOrPrivBase = 0ull; // kind==1: peerPage; kind==2: privateAllocBase
        uint64_t block1Page = 0ull;
        uint64_t block1PeerOrPrivBase = 0ull; // kind==1: peerPage; kind==2: privateAllocBase
        RoBlockSecEpoch block0Sec{};
        RoBlockSecEpoch block1Sec{};
        uint32_t block0PfnSlot = 0u;
        uint32_t block1PfnSlot = 0u;
        uint32_t block0Idx = 0u;
        uint32_t block1Idx = 0u;
        uint8_t block0Kind = 0u;
        uint8_t block1Kind = 0u;
        uint8_t valid = 0u; // 0 = unproven, 1 = RO-guarded mirror range, 2 = non-mirrored heap
    };

    struct DynamicTablePool {
        // Zero-pin weak sharing index for currently live DynamicTableLeases.
        // Never holds strong references and never competes for pool capacity;
        // ~DynamicTableLease unlinks in O(1) under mutex before freeing slots.
        struct ActiveSlotKey {
            uint64_t w0 = 0ull;
            uint64_t w1 = 0ull;
            uint64_t w2 = 0ull;

            bool operator==(const ActiveSlotKey& other) const noexcept = default;
        };
        static_assert(sizeof(ActiveSlotKey) == 24u);
        static_assert(std::is_trivially_copyable_v<ActiveSlotKey>);

        // Sized for real 3D bursts (~17.5k+ live leases) with zero descriptor pinning.
        static constexpr size_t kActiveSrcSets = 8192u;
        static constexpr size_t kActiveContentSets = 8192u;
        static constexpr size_t kActiveRootViewSets = 1024u;
        static constexpr size_t kActiveWays = 4u;
        static_assert((kActiveSrcSets & (kActiveSrcSets - 1u)) == 0u);
        static_assert((kActiveContentSets & (kActiveContentSets - 1u)) == 0u);
        static_assert((kActiveRootViewSets & (kActiveRootViewSets - 1u)) == 0u);

        struct ActiveTableWay {
            DynamicTableLease* lease = nullptr;
            uint64_t keyLo = 0ull;
            uint64_t keyHi = 0ull;
            uint64_t directMirrorEpoch = 0ull;
            uint64_t invalidationEpoch = 0ull;
            uint64_t recordEvictEpoch = 0ull;
            uint64_t pendingEvictEpoch = 0ull;
            uint64_t texEvictEpoch = 0ull;
            uint64_t topologyEpoch = 0ull;
            TableMutationStamp tableMutGen{};
            RangeRoProof roProof{};
            UINT count = 0u;
            UINT maxUavShadowRelSlot = 0u;
            UINT pendingRawCount = 0u;
            uint8_t rawUavDwordMask = 0u;
            bool hasNonTokenSlot = false;
            bool hasViewRecord = false;
            bool hasPendingRaw = false;
            bool hasLazySlot = false;
            bool hasDeferredUmaTex = false;
            bool hasUnresolvedSlot = false;
            bool hasHalfView = false;
            bool hasTitleBackedCbv = false;
            bool fastReuseEligible = false;
            bool fastReuseUsesTokenCmp = false;
        };

        struct ActiveRootViewWay {
            DynamicTableLease* lease = nullptr;
            const ID3D12Resource* resource = nullptr;
            UINT64 alignedOffset = 0ull;
            UINT dwordCount = 0u;
            uint8_t flags = 0u;
        };

        static constexpr size_t kActiveShareLockShards = 32u;
        static_assert((kActiveShareLockShards & (kActiveShareLockShards - 1u)) == 0u);

        struct ActiveShareLockShard {
            mutable descriptor_bridge_detail::SrwLock lock{};
            uint8_t pad[64u - sizeof(descriptor_bridge_detail::SrwLock)]{};
        };
        static_assert(sizeof(ActiveShareLockShard) == 64u);

        struct ActiveShareTables {
            std::array<ActiveShareLockShard, kActiveShareLockShards> srcLocks{};
            std::array<ActiveShareLockShard, kActiveShareLockShards> contentLocks{};
            std::array<ActiveShareLockShard, kActiveShareLockShards> rootLocks{};
            std::unique_ptr<std::array<ActiveTableWay, kActiveWays>[]> srcSets;
            std::unique_ptr<uint8_t[]> srcNextWay;
            std::unique_ptr<std::array<ActiveTableWay, kActiveWays>[]> contentSets;
            std::unique_ptr<uint8_t[]> contentNextWay;
            std::unique_ptr<std::array<ActiveRootViewWay, kActiveWays>[]> rootSets;
            std::unique_ptr<uint8_t[]> rootNextWay;
        };

        DynamicTablePool() = default;
        ~DynamicTablePool() noexcept { CloseAllocationTrace(); }

        ActiveShareTables* ActiveSharePtr() const noexcept
        {
            return activeSharePtr_.load(std::memory_order_acquire);
        }

        ActiveShareTables* EnsureActiveShareTables() const noexcept
        {
            if (auto* existing = activeSharePtr_.load(std::memory_order_acquire)) {
                return existing;
            }
            std::lock_guard<std::mutex> initLock(activeShareInitMutex_);
            if (auto* existing = activeSharePtr_.load(std::memory_order_acquire)) {
                return existing;
            }
            std::unique_ptr<ActiveShareTables> created(new (std::nothrow) ActiveShareTables());
            if (!created) return nullptr;
            created->srcSets.reset(new (std::nothrow) std::array<ActiveTableWay, kActiveWays>[kActiveSrcSets]());
            created->srcNextWay.reset(new (std::nothrow) uint8_t[kActiveSrcSets]());
            created->contentSets.reset(new (std::nothrow) std::array<ActiveTableWay, kActiveWays>[kActiveContentSets]());
            created->contentNextWay.reset(new (std::nothrow) uint8_t[kActiveContentSets]());
            created->rootSets.reset(new (std::nothrow) std::array<ActiveRootViewWay, kActiveWays>[kActiveRootViewSets]());
            created->rootNextWay.reset(new (std::nothrow) uint8_t[kActiveRootViewSets]());
            if (!created->srcSets || !created->srcNextWay ||
                !created->contentSets || !created->contentNextWay ||
                !created->rootSets || !created->rootNextWay) {
                return nullptr;
            }
            ActiveShareTables* const raw = created.get();
            activeShare_ = std::move(created);
            activeSharePtr_.store(raw, std::memory_order_release);
            return raw;
        }

        mutable std::mutex mutex;
        // Protects lazy one-time allocation of activeShare_. Each table family inside
        // ActiveShareTables uses its own 32-way sharded SRW locks (never nested with
        // each other or with pool.mutex).
        mutable std::mutex activeShareInitMutex_;
        mutable std::unique_ptr<ActiveShareTables> activeShare_;
        mutable std::atomic<ActiveShareTables*> activeSharePtr_{nullptr};
        std::atomic<UINT64> activeShareHits{0ull};
        // The bridge owns the optional frame references. A lease owns this pool,
        // so a pool must only observe the bridge's retention set weakly.
        std::weak_ptr<RetainedFrameTables> retainedFrameTables;
        bool (*discardFrameReferences)(const DynamicTablePool&) noexcept = nullptr;
        // Guarded by RetainedFrameTables::mutex. A detached pool never admits
        // another optional reference, even if a prior resolve still owns it.
        mutable uint64_t frameRetentionResumeFrame = 1ull;
        // Lightweight lock-free diagnostics for active-lease sharing effectiveness.
        struct ShareDiagCounters {
            std::atomic<UINT64> liveRecHits{0ull};
            std::atomic<UINT64> notShareHalf{0ull};
            std::atomic<UINT64> notShareNonTok{0ull};
            std::atomic<UINT64> notShareCbvLim{0ull};
            std::atomic<UINT64> notShareCbvFail{0ull};
            std::atomic<UINT64> notShareEpoch{0ull};
            std::atomic<UINT64> epochReject{0ull};
            std::atomic<UINT64> prefixShort{0ull};
            std::atomic<UINT64> keyDiffCbvOnly{0ull};
            std::atomic<UINT64> srcEvicts{0ull};
            std::atomic<UINT64> contentEvicts{0ull};
        };
        mutable ShareDiagCounters shareDiag_{};
        UINT capacity = 0;
        std::atomic<UINT> freeCount{0};
        UINT base = 0;
        // Shared with Heap so ~DynamicTableLease can safely zero liveStrideMapped
        // for [base_ .. base_ + count_) even if Heap is destroyed concurrently.
        mutable std::mutex strideMapMutex;
        std::atomic<uint32_t*> liveStrideMapped{nullptr};
        // Lease slots return to the pool when their fence-tracked keepAlive batch
        // retires. When an allocation cannot find a free run, the queue layer
        // registers this drain (invoked outside pool->mutex) so completed batches
        // retire immediately instead of waiting for the background worker poll.
        using CanSatisfyFn = bool (*)(void*) noexcept;
        using PressureDrainFn = void (*)(void* context, UINT requestedSlots,
                                        CanSatisfyFn canSatisfy, void* canSatisfyCtx) noexcept;
        inline static std::atomic<PressureDrainFn> s_pressureDrainFn{nullptr};
        inline static std::atomic<void*> s_pressureDrainCtx{nullptr};
        inline static std::atomic<UINT64> s_pressureDrainCount{0ull};

        struct Telemetry {
            static constexpr size_t kSizeBuckets = 6u; // 1, 2..16, 17..64, 65..128, 129..256, >256
            UINT capacity = 0u;
            UINT usedSlots = 0u;
            UINT peakUsedSlots = 0u;
            UINT freeSlots = 0u;
            UINT minFreeSlots = 0u;
            UINT largestFreeRun = 0u;
            UINT freeRunCount = 0u;
            UINT liveLeaseCount = 0u;
            UINT peakLiveLeaseCount = 0u;
            UINT64 totalAllocCount = 0u;
            UINT64 totalReleaseCount = 0u;
            UINT64 highEndAllocCount = 0u;
            UINT64 lowEndAllocCount = 0u;
            UINT64 pressureDrainCalls = 0u;
            UINT64 pressureDrainSucceeded = 0u;
            UINT64 pressureDrainFailed = 0u;
            UINT64 activeShareHits = 0u;
            std::array<UINT, kSizeBuckets> peakBucketLeases{};
            std::array<UINT, kSizeBuckets> peakBucketSlots{};
            UINT64 shareLiveRecHits = 0u;
            UINT64 shareNotShareHalf = 0u;
            UINT64 shareNotShareNonTok = 0u;
            UINT64 shareNotShareCbvLim = 0u;
            UINT64 shareNotShareCbvFail = 0u;
            UINT64 shareNotShareEpoch = 0u;
            UINT64 shareEpochReject = 0u;
            UINT64 sharePrefixShort = 0u;
            UINT64 shareKeyDiffCbvOnly = 0u;
            UINT64 shareSrcEvicts = 0u;
            UINT64 shareContentEvicts = 0u;
        };

        static constexpr size_t BucketForCount(UINT count) noexcept
        {
            if (count <= 1u) return 0u;
            if (count <= 16u) return 1u;
            if (count <= 64u) return 2u;
            if (count <= 128u) return 3u;
            if (count <= 256u) return 4u;
            return 5u;
        }

        void Init(UINT baseSlot, UINT size, UINT64 heapId = 0ull);
        static bool TriggerPressureDrain(UINT requestedSlots,
                                         const DynamicTablePool* targetPool = nullptr,
                                         bool fromHighEnd = false) noexcept;
        void RecordPressureDrainResult(bool succeeded) noexcept;
        Telemetry SnapshotTelemetry() const noexcept;
        // Captured under the same lock as the unsuccessful allocation, before retirement.
        struct AllocationFailure {
            UINT requested = 0u;
            UINT capacity = 0u;
            UINT freeSlots = 0u;
            UINT largestFreeRun = 0u;
            UINT liveLeases = 0u;
            UINT freeRuns = 0u;
        };
        // Single attempt under mutex. Pressure drain/retry is the caller's
        // responsibility outside the mutex.
        bool AllocateDynamicSlice(UINT count,
                                  UINT& outBase,
                                  bool fromHighEnd = false,
                                  AllocationFailure* failure = nullptr,
                                  bool allowWideZoneSpill = true) noexcept;
        void ReleaseLeaseSlice(UINT first, UINT count,
                               DynamicTableLease* lease) noexcept;
        void ReleaseDynamicSlice(UINT first, UINT count) noexcept;
        // Caller holds mutex. Exact largest contiguous interval, not a
        // historical failed request or a scan of the descriptor bitmap.
        UINT LargestFreeRunLocked() const noexcept;

    private:
        // Pressure relief is sufficient only if small high-end leases fit without spilling.
        bool CanSatisfyLocked(UINT count, bool fromHighEnd) const noexcept;
        static constexpr UINT kNone = UINT_MAX;
        static constexpr UINT kAllocated = 1u << 31u;
        static constexpr UINT kBucketShift = 8u; // 256 slots per address bucket
        struct Run {
            UINT length = 0u; // high bit: allocated; zero: interior
            UINT prev = kNone;
            UINT next = kNone;
        };
        // Fixed-capacity metadata: retirement never allocates or throws.
        // Boundary tags coalesce adjacent runs; an address-bucketed max-segment
        // tree packs low-end wide tables from 0 upward and high-end small/pinned
        // leases from capacity downward so the two streams never interleave.
        std::vector<Run> runs_;
        std::vector<UINT> endTags_;
        std::vector<UINT> bucketHeads_;
        std::vector<UINT> segMax_;
        UINT segBase_ = 0u;
        bool metadataInitialized_ = false;
        std::array<UINT, Telemetry::kSizeBuckets> liveBucketLeases_{};
        std::array<UINT, Telemetry::kSizeBuckets> liveBucketSlots_{};
        Telemetry telemetry_{};
        mutable std::atomic<UINT64> pressureDrainCalls_{0ull};
        void* allocationTrace_ = nullptr;
        void OpenAllocationTrace(UINT64 heapId) noexcept;
        void CloseAllocationTrace() noexcept;
        void TraceAllocationLocked(UINT count, bool highEnd, bool allocated, UINT slot) noexcept;
        void TraceReleaseLocked(UINT slot, UINT count, bool released) noexcept;
        void TraceOperationLocked(UINT kind, UINT slot, UINT count) noexcept;
        bool EnsureMetadataInitializedLocked() noexcept;
        void UpdateBucketMax(UINT bucket, UINT newMax) noexcept;
        void InsertFreeRun(UINT start, UINT length) noexcept;
        void RemoveFreeRun(UINT start) noexcept;
        UINT WideZoneReserveEndLocked() const noexcept;
        bool TryAllocateLocked(UINT count, UINT& outBase, bool fromHighEnd = false,
                               bool allowWideZoneSpill = true) noexcept;
        void UnlinkActiveLease(DynamicTableLease* lease) noexcept;
        void ReleaseDynamicSliceLocked(UINT first, UINT count) noexcept;
    };

    // Lazy-paged lock-free refcount table tracking active direct-visible CBV slot pins.
    // Replaces per-slot shared_ptr<uint8_t> + unordered_map allocations under ViewStripe::mutex
    // with a single atomic fetch_add/fetch_sub per pin and a lock-free atomic load on checks.
    struct DirectCbvPinTable final {
        static constexpr UINT kPageShift = 12u;
        static constexpr UINT kPageSize = 1u << kPageShift;
        static constexpr UINT kPageMask = kPageSize - 1u;

        explicit DirectCbvPinTable(UINT maxSlots) noexcept
            : slotCount(maxSlots),
              pageCount(maxSlots > 0u ? (((maxSlots - 1u) >> kPageShift) + 1u) : 0u)
        {
            if (pageCount > 0u) {
                pages.reset(new (std::nothrow) std::atomic<std::atomic<uint32_t>*>[pageCount]{});
                if (!pages) {
                    pageCount = 0u;
                    slotCount = 0u;
                }
            }
        }

        ~DirectCbvPinTable() noexcept
        {
            if (pages) {
                for (UINT p = 0u; p < pageCount; ++p) {
                    delete[] pages[p].exchange(nullptr, std::memory_order_acq_rel);
                }
            }
        }

        DirectCbvPinTable(const DirectCbvPinTable&) = delete;
        DirectCbvPinTable& operator=(const DirectCbvPinTable&) = delete;

        bool Pin(UINT slot) noexcept
        {
            if (!pages || slot >= slotCount) {
                return false;
            }
            const UINT pageIdx = slot >> kPageShift;
            std::atomic<uint32_t>* page = pages[pageIdx].load(std::memory_order_acquire);
            if (!page) {
                std::lock_guard<std::mutex> lock(allocMutex);
                page = pages[pageIdx].load(std::memory_order_relaxed);
                if (!page) {
                    page = new (std::nothrow) std::atomic<uint32_t>[kPageSize]{};
                    if (!page) {
                        return false;
                    }
                    pages[pageIdx].store(page, std::memory_order_release);
                }
            }
            page[slot & kPageMask].fetch_add(1u, std::memory_order_acq_rel);
            return true;
        }

        void Unpin(UINT slot) noexcept
        {
            if (!pages || slot >= slotCount) {
                return;
            }
            const UINT pageIdx = slot >> kPageShift;
            std::atomic<uint32_t>* page = pages[pageIdx].load(std::memory_order_acquire);
            if (page) {
                page[slot & kPageMask].fetch_sub(1u, std::memory_order_acq_rel);
            }
        }

        bool IsPinned(UINT slot) const noexcept
        {
            if (!pages || slot >= slotCount) {
                return false;
            }
            const UINT pageIdx = slot >> kPageShift;
            const std::atomic<uint32_t>* page = pages[pageIdx].load(std::memory_order_acquire);
            return page != nullptr && page[slot & kPageMask].load(std::memory_order_acquire) != 0u;
        }

        UINT slotCount = 0u;
        UINT pageCount = 0u;
        mutable std::mutex allocMutex;
        std::unique_ptr<std::atomic<std::atomic<uint32_t>*>[]> pages;
    };

    // The queue already fence-retires IUnknown keep-alive objects. The lease owns
    // everything it needs independently of the title heap wrapper and bridge.
    class DynamicTableLease final : public IUnknown {
    public:
        struct PublishedUavBinding {
            UINT slot = 0u;
            UINT encodedStride = 0u; // Guest stride before conversion to a raw desktop UAV.
            ID3D12Resource* resource = nullptr;
            ID3D12Resource* counter = nullptr;
            D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
        };
        struct UnresolvedUavPublication {
            UINT slot = UINT_MAX;
            const char* origin = nullptr;
            UINT tokenKindAndGen = 0u;
            UINT slotState = 0u;
            bool hasToken = false;
            bool hasSlotState = false;
        };

        UINT BaseIndex() const noexcept { return base_; }
        UINT Count() const noexcept { return count_; }
        bool HasUnresolvedSlot() const noexcept { return hasUnresolvedSlot_; }
        bool HasDeferredUmaTex() const noexcept { return hasDeferredUmaTex_; }
        bool HasDeferredPlaceholder() const noexcept { return hasDeferredPlaceholder_; }
        bool HasRetiredUmaBacking() const noexcept;
        bool HasLazySlot() const noexcept { return hasLazySlot_; }
        bool HasPublishedUavBindings() const noexcept { return hasPublishedUavBindings_; }
        std::span<const PublishedUavBinding> PublishedUavBindings() const noexcept { return publishedUavBindings_; }
        const UnresolvedUavPublication& FirstUnresolvedUavPublication() const noexcept {
            return firstUnresolvedUavPublication_;
        }
        UINT FirstUnresolvedUavSlot() const noexcept { return FirstUnresolvedUavPublication().slot; }
        void AppendRetainedResources(std::vector<IUnknown*>& objects) const;
        bool TryAddRef() noexcept
        {
            ULONG cur = references_.load(std::memory_order_relaxed);
            while (cur != 0u) {
                if (references_.compare_exchange_weak(
                        cur, cur + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    return true;
                }
            }
            return false;
        }
        const std::vector<UavShadowEntry>& UavShadows() const noexcept { return uavShadows_; }
        const d3d12_internal::TableResourceAccessSummaryPtr& ResourceAccessSummary() const noexcept
        {
            return resourceAccessSummary_;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            if (!out) {
                return E_POINTER;
            }
            *out = nullptr;
            if (iid != __uuidof(IUnknown)) {
                return E_NOINTERFACE;
            }
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }

        ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }

        ULONG STDMETHODCALLTYPE Release() override;

    private:
        friend class ScarlettDescriptorBridge;
        friend struct DynamicTablePool;
        friend struct RetainedFrameTables;
        friend struct DescriptorBindingPlanCache;
        ~DynamicTableLease();

        struct DirectCbvItem {
            UINT slot = 0u;
            CbvSnapshotPtr snapshot;
        };
        static constexpr size_t kInlineDirectCbvCap = 4u;
        static constexpr size_t kInlineResourceCap = 12u;

        bool HasInlineOrRecentResource(const ID3D12Resource* res) const noexcept
        {
            if (!res) return true;
            for (uint8_t i = 0u; i < inlineResourceCount_; ++i) {
                if (inlineResources_[i].Get() == res) return true;
            }
            const size_t n = resources_.size();
            const size_t start = (n > 4u) ? (n - 4u) : 0u;
            for (size_t i = start; i < n; ++i) {
                if (resources_[i].Get() == res) return true;
            }
            return false;
        }

        void PushResourceUnchecked(ComPtr<ID3D12Resource> res)
        {
            if (!res) return;
            if (inlineResourceCount_ < kInlineResourceCap) {
                inlineResources_[inlineResourceCount_++] = std::move(res);
            } else {
                resources_.push_back(std::move(res));
            }
        }

        void PushResource(ComPtr<ID3D12Resource> res)
        {
            if (!res || HasInlineOrRecentResource(res.Get())) return;
            PushResourceUnchecked(std::move(res));
        }

        void PushResource(ID3D12Resource* res)
        {
            if (!res || HasInlineOrRecentResource(res)) return;
            if (inlineResourceCount_ < kInlineResourceCap) {
                inlineResources_[inlineResourceCount_++] = res;
            } else {
                resources_.emplace_back(res);
            }
        }

        void NoteUnresolvedUavSlot(UnresolvedUavPublication publication) noexcept
        {
            if (publication.slot < firstUnresolvedUavPublication_.slot) {
                firstUnresolvedUavPublication_ = publication;
            }
            hasUnresolvedSlot_ = true;
        }

        // The caller retains the exact resources in views_ or PushResource
        // before publishing the immutable slice. A typed null has no writer.
        void NotePublishedUav(UINT slot, ID3D12Resource* resource, ID3D12Resource* counter,
                             const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc, UINT encodedStride)
        {
            if (resource) {
                publishedUavBindings_.push_back({slot, encodedStride, resource, counter, desc});
            } else if (counter || desc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN) {
                NoteUnresolvedUavSlot({slot, counter ? "descriptor-counter-without-resource" :
                    "descriptor-null-without-type"});
            }
        }

        std::atomic<ULONG> references_{1};
        std::shared_ptr<DynamicTablePool> pool_;
        std::shared_ptr<DirectCbvPinTable> directCbvPinTable_;
        ComPtr<ID3D12DescriptorHeap> visible_;
        ComPtr<ID3D12Resource> strides_;
        ComPtr<ID3D12Resource> viewAddresses_;
        std::array<DirectCbvItem, kInlineDirectCbvCap> inlineDirectCbvs_{};
        uint8_t inlineDirectCbvCount_ = 0u;
        uint8_t inlineResourceCount_ = 0u;
        std::array<ComPtr<ID3D12Resource>, kInlineResourceCap> inlineResources_{};
        std::vector<DirectCbvItem> overflowDirectCbvs_;
        std::vector<std::shared_ptr<const NativeView>> views_;
        std::vector<CbvSnapshotPtr> cbvSnapshots_;
        std::vector<ComPtr<ID3D12Resource>> resources_;
        std::vector<UavShadowEntry> uavShadows_;
        std::vector<PublishedUavBinding> publishedUavBindings_;
        d3d12_internal::TableResourceAccessSummaryPtr resourceAccessSummary_;
        std::vector<DynamicTablePool::ActiveSlotKey> activeSlotKeys_;
        std::vector<CpuMirrorToken> activeTokenSnapshot_;
        struct PendingRawPublication {
            ID3D12Resource* resource = nullptr; // Retained by this lease.
            uint64_t vaEpoch = 0ull;
            uint64_t titleVa = 0ull;
            uint32_t recordId = 0u;
            uint32_t kindAndGen = 0u;
            uint32_t encodedStride = 0u;
            uint16_t vaShard = 0u;
            uint16_t slot = 0u;
        };
        struct FastCbvCheck {
            UINT relSlot = 0u;
            uint64_t titleAddr = 0ull;
            uint64_t baseSig = 0ull;
            UINT titleSize = 0u;
            uint64_t expectedGpuVa = 0ull;
            UINT expectedSize = 0u;
        };
        static constexpr size_t kMaxFastCbvSlots = 8u;
        std::array<FastCbvCheck, kMaxFastCbvSlots> fastCbvChecks_{};
        uint8_t fastCbvCount_ = 0u;
        bool fastCbvEligible_ = false;
        std::vector<PendingRawPublication> activePendingRawPublications_;
        std::vector<std::shared_ptr<const std::atomic<bool>>> umaBackingFlags_;
        void TrackUmaBacking(const UmaBackingSpan& backing);
        std::atomic<int32_t> activeSrcSlot_{-1};
        std::atomic<int32_t> activeContentSlot_{-1};
        std::atomic<int32_t> activeRootSlot_{-1};
        mutable std::atomic<uint64_t> verifiedRecordEvictEpoch_{0ull};
        mutable std::atomic<uint64_t> verifiedPendingEvictEpoch_{0ull};
        mutable std::atomic<uint64_t> verifiedDirectMirrorEpoch_{0ull};
        UINT base_ = 0;
        UINT count_ = 0;
        UINT maxUavShadowRelSlot_ = 0u;
        UnresolvedUavPublication firstUnresolvedUavPublication_{};
        bool hasNonZeroStride_ = false;
        bool hasUnresolvedSlot_ = false;
        bool hasDeferredUmaTex_ = false;
        bool hasDeferredPlaceholder_ = false;
        bool hasLazySlot_ = false;
        bool hasPublishedUavBindings_ = false;
        bool rawTwinPublished_ = false;
        bool frameRetentionEligible_ = false; // Initialized before active sharing publication.
        std::atomic<uint64_t> retainedFrame_{0ull};
    };

private:
    static constexpr size_t kPendingRawVaShardCount = 256u;
    static constexpr size_t kMaxPendingRawVaSpansPerShard = 16384u;
    static constexpr size_t kPendingRawVaPointMemoSlots = 16384u;
    static constexpr UINT64 kPendingRawVaPageShift = 20u; // 1 MiB page shards (256 MiB stride)
    static constexpr UINT64 kPendingRawVaPageBytes = UINT64{1} << kPendingRawVaPageShift;
    static constexpr uint16_t kPendingRawVaShardGlobal = 0xFFFFu;
    static constexpr uint16_t kPendingRawVaShardZeroVa = 0xFFFEu;
    static constexpr uint16_t kPendingRawVaShardTopology = 0xFFFDu;

    static constexpr uint8_t kPendingRawEpochModeTopology = 0u;
    static constexpr uint8_t kPendingRawEpochModeShardOk = 1u;
    static constexpr uint8_t kPendingRawEpochModeShardNull = 2u;
    static constexpr uint8_t kPendingRawEpochModeZeroVa = 3u;
    static constexpr uint8_t kPendingRawEpochModeGlobalInv = 4u;

    struct PendingRawEpochStamp {
        uint64_t epoch = 0ull;
        uint16_t guardShard = kPendingRawVaShardTopology;
        uint8_t epochMode = kPendingRawEpochModeTopology;
        uint8_t vaShard = 0u;
        uint8_t nullRetryBucket = 0u;
    };

public:
    class Heap {
    public:
        ~Heap();

        Heap(const Heap&) = delete;
        Heap& operator=(const Heap&) = delete;

        SIZE_T CpuStart() const
        {
            return static_cast<SIZE_T>(cpuRanges_[0].count ? cpuRanges_[0].base : cpuRanges_[1].base);
        }

        UINT64 GpuStart() const { return gpuRanges_[0].count ? gpuRanges_[0].base : gpuRanges_[1].base; }
        UINT LogicalCount() const { return cpuRanges_[1].count; }
        UINT VisibleCount() const { return gpuRanges_[1].count; }
        UINT DirectVisibleCount() const { return cpuRanges_[2].count; }
        UINT RawViewsBase() const noexcept { return rawViewsBase_; }
        UINT TranslatedViewHeapLimit() const noexcept { return translatedViewHeapLimit_; }
        bool HasRawTwinStaging() const noexcept { return rawTwinStaging_ != nullptr; }
        bool HasRawTwins() const noexcept { return rawViewsBase_ != 0u && visible_ != nullptr; }
        bool HasRawTwinSlot(UINT visibleSlot) const noexcept
        {
            const UINT effectiveLimit = translatedViewHeapLimit_ != 0u
                ? translatedViewHeapLimit_ : (rawViewsBase_ != 0u ? rawViewsBase_ - 1u : 0u);
            return rawViewsBase_ != 0u && visible_ != nullptr &&
                visibleSlot < effectiveLimit &&
                UINT64{visibleSlot} + UINT64{rawViewsBase_} < UINT64{VisibleCount()};
        }
        D3D12_CPU_DESCRIPTOR_HANDLE RawTwinStagingCpuAt(UINT index) const noexcept
        {
            return (rawTwinStaging_ != nullptr && index < LogicalCount())
                ? D3D12_CPU_DESCRIPTOR_HANDLE{
                      static_cast<SIZE_T>(rawTwinStagingStart_ + UINT64{cpuRanges_[1].increment} * index)}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }
        D3D12_CPU_DESCRIPTOR_HANDLE RawTwinVisibleCpuAt(UINT visibleSlot) const noexcept
        {
            return HasRawTwinSlot(visibleSlot)
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(cpuRanges_[2].At(visibleSlot + rawViewsBase_))}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }
        bool IsShaderVisible() const noexcept { return visible_ != nullptr; }
        UINT GetSlotEncodedStride(UINT slot) const noexcept
        {
            return slot < slotEncodedStrides_.size()
                ? slotEncodedStrides_[slot].load(std::memory_order_acquire) : 0u;
        }
        ID3D12DescriptorHeap* NativeVisibleHeap() const { return visible_.Get(); }

        HRESULT ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                           bool requireInitialized = false) const;

        UINT DirectTitleCbvCount() const noexcept {
            return directTitleCbvCount_.load(std::memory_order_acquire);
        }
        size_t StripeTitleCbvCount(UINT slot) const noexcept {
            if (!viewStripes_) return 0u;
            auto& stripe = ViewStripe(slot);
            std::lock_guard<std::recursive_mutex> lock(stripe.mutex);
            return stripe.titleCbvSlots.size();
        }
        UINT StripeFirstTitleCbvSlot(UINT slot) const noexcept {
            if (!viewStripes_) return UINT_MAX;
            auto& stripe = ViewStripe(slot);
            std::lock_guard<std::recursive_mutex> lock(stripe.mutex);
            return stripe.titleCbvSlots.empty() ? UINT_MAX : stripe.titleCbvSlots[0];
        }
        bool MirrorRangeValidated() const noexcept { return mirrorRangeValidated_; }
        uint64_t MirrorRoArmedCount() const noexcept {
            std::lock_guard<std::mutex> lock(mirrorRoMutex_);
            return mirrorRoArmedCount_;
        }
        size_t MirrorRoUnarmedCount() const noexcept {
            std::lock_guard<std::mutex> lock(mirrorRoMutex_);
            return mirrorRoUnarmedIndices_.size();
        }
        uint64_t CbvRoArmedCount() const noexcept {
            std::lock_guard<std::mutex> lock(cbvRoMutex_);
            return cbvRoArmedCount_;
        }
        void ClearLastSyncedTokenSig(UINT slot, bool invalidateMirrorRo = true) const noexcept {
            StoreLastSyncedTokenSig(slot, 0ull, false, invalidateMirrorRo);
        }

    private:
        friend class ScarlettDescriptorBridge;
        friend struct pc_compat::DescriptorBridgeTestAccess;

        static constexpr uint8_t kSlotStateUninitialized = 0u;
        static constexpr uint8_t kSlotStateNative = 1u;
        static constexpr uint8_t kSlotStateLazyPlaceholder = 2u;
        static constexpr uint8_t kSlotStatePendingRaw = 3u;
        static constexpr uint8_t kSlotStateDeferredPlaceholder = 4u;
        static constexpr UINT kPendingPageShift = 12u;
        static constexpr UINT kPendingPageSize = 1u << kPendingPageShift;
        static constexpr UINT kPendingPageMask = kPendingPageSize - 1u;
        static constexpr UINT kPendingStripeCount = 256u;

        static constexpr uint8_t kPendingStateEmpty = 0u;
        static constexpr uint8_t kPendingStatePending = 1u;
        static constexpr uint8_t kPendingStateMaterializedOk = 2u;
        static constexpr uint8_t kPendingStateMaterializedNull = 3u;

        struct PendingRawSlot {
            uint8_t resBytes[56]{};
            uint8_t viewBytes[64]{};
            uint8_t resLen = 0u;
            uint8_t viewLen = 0u;
            uint8_t isUav = 0u;
            uint8_t state = kPendingStateEmpty;
            uint8_t nativeCommitClaim = 0u;
            uint8_t vaShard = 0u;
            uint8_t vaEpochMode = kPendingRawEpochModeTopology;
            uint8_t nullRetryBucket = 0u;
            // VA rebinding already clears reserved when invalidating a slot.
            uint32_t reserved = 0u;
            uint32_t materializedEpochHigh = 0u;
            uint64_t seq = 0ull;
            CpuMirrorToken cachedMirrorToken{};

            uint64_t MaterializedEpoch() const noexcept
            {
                return (uint64_t{materializedEpochHigh} << 32u) | uint64_t{reserved};
            }

            uint16_t GuardShardTag() const noexcept
            {
                switch (vaEpochMode) {
                case kPendingRawEpochModeShardOk:
                case kPendingRawEpochModeShardNull:
                    return static_cast<uint16_t>(vaShard);
                case kPendingRawEpochModeZeroVa:
                    return kPendingRawVaShardZeroVa;
                case kPendingRawEpochModeGlobalInv:
                    return kPendingRawVaShardGlobal;
                default:
                    return kPendingRawVaShardTopology;
                }
            }

            PendingRawEpochStamp MakeEpochStamp() const noexcept
            {
                return PendingRawEpochStamp{
                    MaterializedEpoch(), GuardShardTag(), vaEpochMode, vaShard, nullRetryBucket};
            }

            void SetMaterializedEpoch(uint64_t epoch,
                                      uint8_t mode = kPendingRawEpochModeTopology,
                                      uint8_t shard = 0u,
                                      uint8_t retryBucket = 0u) noexcept
            {
                reserved = static_cast<uint32_t>(epoch);
                materializedEpochHigh = static_cast<uint32_t>(epoch >> 32u);
                vaEpochMode = mode;
                vaShard = shard;
                nullRetryBucket = retryBucket;
            }
        };
        static_assert(sizeof(PendingRawSlot) == 176u, "PendingRawSlot size must remain 176 bytes");

        struct PendingStripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
            uint8_t pad_[64u - sizeof(descriptor_bridge_detail::SrwLock)]{};
        };
        static_assert(sizeof(PendingStripe) == 64u, "PendingStripe must span one cache line");

        PendingStripe& PendingRawStripe(UINT index) const noexcept
        {
            return pendingRawStripes_[index & (kPendingStripeCount - 1u)];
        }

        bool IsPendingRawDirty(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            return pendingRawDirtyBits_ != nullptr &&
                word < pendingRawDirtyWordCount_ &&
                (pendingRawDirtyBits_[word].load(std::memory_order_acquire) & (uint64_t{1} << (index & 63u))) != 0ull;
        }

        void SetPendingRawDirty(UINT index) const noexcept;

        bool ClearPendingRawDirty(UINT index) const noexcept;

        // A dirty bit describes unpublished native state, not ownership of decode
        // work. A second recording thread must still see it while a decode runs.
        uint64_t ReadPendingRawDirtyWord(UINT word, uint64_t mask) const noexcept
        {
            if (!pendingRawDirtyBits_ || word >= pendingRawDirtyWordCount_ || mask == 0ull) {
                return 0ull;
            }
            const uint64_t cur = pendingRawDirtyBits_[word].load(std::memory_order_acquire);
            if (cur == 0ull) {
                descriptor_bridge_detail::PruneDirtyWord(pendingRawDirtyL0Bits_.get(), pendingRawDirtyL0WordCount_,
                    word, pendingRawDirtyBits_[word]);
            }
            return cur & mask;
        }

        void SetDeferredTexPending(UINT index) const noexcept;

        void ClearDeferredTexPending(UINT index) const noexcept;

        uint64_t ClaimDeferredTexPendingWord(UINT word, uint64_t mask) const noexcept;

        void RestoreDeferredTexPendingBits(UINT word, uint64_t bits) const noexcept;

        void SetDeferredTexNoAccess(UINT index) const noexcept;

        void ClearDeferredTexNoAccess(UINT index) const noexcept;

        uint64_t ClaimDeferredTexNoAccessWord(UINT word, uint64_t mask) const noexcept;

        void RestoreDeferredTexNoAccessBits(UINT word, uint64_t bits) const noexcept;

        PendingRawSlot* GetPendingRawSlot(UINT index) const noexcept
        {
            const UINT pageIdx = index >> kPendingPageShift;
            if (!pendingRawPages_ || pageIdx >= pendingRawPageCount_) {
                return nullptr;
            }
            PendingRawSlot* page = pendingRawPages_[pageIdx].load(std::memory_order_acquire);
            return page ? &page[index & kPendingPageMask] : nullptr;
        }

        PendingRawSlot* EnsurePendingRawSlot(UINT index) const noexcept;

        Heap() = default;

        D3D12_CPU_DESCRIPTOR_HANDLE CpuAt(UINT index) const
        {
            return {static_cast<SIZE_T>(cpuRanges_[1].At(index))};
        }

        void InvalidateWriteMemo(UINT) const noexcept
        {
        }

        void SetEncodedStride(UINT index, UINT encoded) noexcept
        {
            if (index < slotEncodedStrides_.size()) {
                // A failed NativeView installation has no lifetime pin.
                // Do not expose a writable image handle in that case.
                if (stride_layout::IsTextureUav(encoded) &&
                    !slotQuickKeys_[index].load(std::memory_order_acquire)) encoded = 0u;
                uint32_t* const mapped = liveStrideMapped_.load(std::memory_order_acquire);
                if (slotEncodedStrides_[index].load(std::memory_order_acquire) == encoded) {
                    if (!mapped) {
                        return;
                    }
                    if (index < DirectVisibleCount() && index < kLiveStrideTableDwords &&
                        mapped[index] == encoded) {
                        return;
                    }
                }
                const uint32_t prev = slotEncodedStrides_[index].exchange(encoded, std::memory_order_seq_cst);
                if (prev != encoded) {
                    strideGeneration_.fetch_add(1u, std::memory_order_seq_cst);
                    // Deferred writes can revoke a tag before replacing the pinned view.
                    if (index < DirectVisibleCount() &&
                        ((prev & stride_layout::kindBitsMask) == stride_layout::texture2D ||
                         (encoded & stride_layout::kindBitsMask) == stride_layout::texture2D))
                        directTextureUavEpoch_.fetch_add(1ull, std::memory_order_release);
                }
                if (uint32_t* mappedAfter = liveStrideMapped_.load(std::memory_order_seq_cst)) {
                    if (index < DirectVisibleCount() && index < kLiveStrideTableDwords) {
                        mappedAfter[index] = encoded;
                    }
                }
            }
        }

        ID3D12Resource* AcquireLiveStrideBuffer(ID3D12Device* device) const noexcept;
        ID3D12Resource* AcquireLiveViewAddressBuffer(
            ID3D12Device* device,
            const ScarlettResourceAddressRegistry* resourceRegistry = nullptr) const noexcept;

        bool IsDirty(UINT index) const noexcept
        {
            return !dirtySlots_.empty() &&
                (dirtySlots_[index >> 6u].load(std::memory_order_acquire) & (1ull << (index & 63u)));
        }

        static constexpr UINT kTableMutBlockShift = 6u; // 64 slots per block
        static constexpr UINT kTableMutBlockSize = 1u << kTableMutBlockShift;

        void BumpTableMutationGen(UINT startSlot, UINT count = 1u) const noexcept
        {
            if (count == 0u || !tableBlockMutGen_ || tableBlockMutGenCount_ == 0u) return;
            const UINT logical = LogicalCount();
            if (startSlot >= logical) return;
            const UINT n = (std::min)(count, logical - startSlot);
            const UINT firstBlk = startSlot >> kTableMutBlockShift;
            const UINT lastBlk = (std::min)((startSlot + n - 1u) >> kTableMutBlockShift, tableBlockMutGenCount_ - 1u);
            for (UINT b = firstBlk; b <= lastBlk; ++b) {
                tableBlockMutGen_[b].fetch_add(1ull, std::memory_order_release);
            }
        }

        TableMutationStamp SnapshotTableMutationStamp(UINT startSlot, UINT count) const noexcept
        {
            // Range mutations are tracked by block generations. Keep the original
            // fixed seed so existing stamp comparisons retain their meaning.
            constexpr uint64_t heapGen = 1ull;
            if (count == 0u || !tableBlockMutGen_ || tableBlockMutGenCount_ == 0u) {
                return TableMutationStamp{heapGen, 0ull};
            }
            const UINT logical = LogicalCount();
            if (startSlot >= logical) {
                return TableMutationStamp{heapGen, 0ull};
            }
            const UINT n = (std::min)(count, logical - startSlot);
            const UINT firstBlk = startSlot >> kTableMutBlockShift;
            const UINT lastBlk = (std::min)((startSlot + n - 1u) >> kTableMutBlockShift, tableBlockMutGenCount_ - 1u);
            const auto mix64 = [](uint64_t x) noexcept -> uint64_t {
                x += 0x9E3779B97F4A7C15ull;
                x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
                x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
                return x ^ (x >> 31u);
            };
            const uint64_t g0 = tableBlockMutGen_[firstBlk].load(std::memory_order_acquire);
            if (firstBlk == lastBlk) {
                return TableMutationStamp{g0, heapGen};
            }
            if (lastBlk == firstBlk + 1u) {
                const uint64_t g1 = tableBlockMutGen_[lastBlk].load(std::memory_order_acquire);
                return TableMutationStamp{g0 ^ mix64(heapGen), g1 ^ mix64(heapGen + 1ull)};
            }
            uint64_t lo = mix64(heapGen ^ uint64_t{firstBlk});
            uint64_t hi = mix64(heapGen ^ (uint64_t{lastBlk} << 32u));
            for (UINT b = firstBlk; b <= lastBlk; ++b) {
                const uint64_t g = tableBlockMutGen_[b].load(std::memory_order_acquire);
                lo = mix64(lo ^ g);
                hi = mix64(hi ^ (g + uint64_t{b} * 0x9E3779B97F4A7C15ull));
            }
            return TableMutationStamp{lo, hi};
        }

        void SetDirty(UINT index, bool value) noexcept
        {
            const UINT wordIdx = index >> 6u;
            const auto bit = 1ull << (index & 63u);
            auto& word = dirtySlots_[wordIdx];
            if (value) {
                const uint64_t prev = word.fetch_or(bit, std::memory_order_acq_rel);
                if (dirtySlotsL0Bits_ != nullptr && dirtySlotsL0WordCount_ > 0u) {
                    descriptor_bridge_detail::PublishDirtyWord(
                        dirtySlotsL0Bits_.get(), dirtySlotsL0WordCount_, wordIdx);
                }
                BumpTableMutationGen(index, 1u);
                if ((prev & bit) == 0ull && index < DirectVisibleCount()) {
                    directVisibleDirtyCount_.fetch_add(1ull, std::memory_order_release);
                    if (shaderVisibleDirectDirtyCounter_ != nullptr) {
                        shaderVisibleDirectDirtyCounter_->fetch_add(1ull, std::memory_order_release);
                    }
                    if (visibleWorkEpochs_) {
                        visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
                    }
                }
            } else if (word.load(std::memory_order_relaxed) & bit) {
                const uint64_t prev = word.fetch_and(~bit, std::memory_order_acq_rel);
                if ((prev & bit) != 0ull && index < DirectVisibleCount()) {
                    directVisibleDirtyCount_.fetch_sub(1ull, std::memory_order_release);
                    if (shaderVisibleDirectDirtyCounter_ != nullptr) {
                        shaderVisibleDirectDirtyCounter_->fetch_sub(1ull, std::memory_order_release);
                    }
                }
                if ((prev & ~bit) == 0ull && dirtySlotsL0Bits_ != nullptr && dirtySlotsL0WordCount_ > 0u) {
                    descriptor_bridge_detail::PruneDirtyWord(
                        dirtySlotsL0Bits_.get(), dirtySlotsL0WordCount_, wordIdx, word);
                }
            }
        }

        NativeViewStripe& ViewStripe(UINT index) const noexcept
        {
            return viewStripes_[index & (kNativeViewStripeCount - 1u)];
        }

        bool HasMetaBit(UINT index) const noexcept
        {
            const UINT word = index >> 6u;
            if (!metaBits_ || word >= metaWordCount_) {
                return false;
            }
            return (metaBits_[word].load(std::memory_order_acquire) & (1ull << (index & 63u))) != 0ull;
        }

        bool HasAnyMetaBitInRange(UINT index, UINT count) const noexcept;

        void SetMetaBit(UINT index) noexcept
        {
            const UINT word = index >> 6u;
            if (metaBits_ && word < metaWordCount_) {
                metaBits_[word].fetch_or(1ull << (index & 63u), std::memory_order_release);
            }
        }

        void ClearMetaBit(UINT index) noexcept
        {
            const UINT word = index >> 6u;
            if (metaBits_ && word < metaWordCount_) {
                metaBits_[word].fetch_and(~(1ull << (index & 63u)), std::memory_order_release);
            }
        }

        static constexpr size_t kMaxRetiredUavShadows = 256u;

        void RetireUavShadowLocked(ComPtr<ID3D12Resource>&& oldShadow) noexcept
        {
            if (!oldShadow) {
                return;
            }
            retiredUavShadows_[retiredUavShadowCursor_ & (kMaxRetiredUavShadows - 1u)] = std::move(oldShadow);
            ++retiredUavShadowCursor_;
        }

        bool EraseRawTwinShadowLocked(UINT index) noexcept
        {
            if (rawTwinShadowSlots_.empty()) {
                return false;
            }
            const auto it = rawTwinShadowSlots_.find(index);
            if (it == rawTwinShadowSlots_.end()) {
                return false;
            }
            if (IsBindlessReadOnlyShadow(it->second)) BumpBindlessDirectBufferEpoch(index);
            RetireUavShadowLocked(std::move(it->second.shadowResource));
            rawTwinShadowSlots_.erase(it);
            if (bridgeRawTwinShadowEpoch_ != nullptr) {
                bridgeRawTwinShadowEpoch_->fetch_add(1ull, std::memory_order_release);
            }
            return true;
        }

        bool EraseUavShadowLocked(UINT index) noexcept
        {
            bool erased = false;
            if (!uavShadowSlots_.empty()) {
                const auto it = uavShadowSlots_.find(index);
                if (it != uavShadowSlots_.end()) {
                    if (IsBindlessReadOnlyShadow(it->second)) BumpBindlessDirectBufferEpoch(index);
                    RetireUavShadowLocked(std::move(it->second.shadowResource));
                    uavShadowSlots_.erase(it);
                    erased = true;
                }
            }
            if (EraseRawTwinShadowLocked(index)) {
                erased = true;
            }
            return erased;
        }

        bool HasAnyUavShadowAtLocked(UINT index) const noexcept
        {
            return (!uavShadowSlots_.empty() && uavShadowSlots_.find(index) != uavShadowSlots_.end()) ||
                   (!rawTwinShadowSlots_.empty() && rawTwinShadowSlots_.find(index) != rawTwinShadowSlots_.end());
        }

        // Requires heapMutex_. Count both native view shadows and raw twins.
        void SyncUavShadowCountLocked() noexcept
        {
            const auto next = static_cast<uint32_t>(uavShadowSlots_.size() + rawTwinShadowSlots_.size());
            const uint32_t prev = uavShadowCount_.exchange(next, std::memory_order_acq_rel);
            if (next != prev && bridgeUavShadowCounter_ != nullptr) {
                bridgeUavShadowCounter_->fetch_add(
                    static_cast<int64_t>(next) - static_cast<int64_t>(prev),
                    std::memory_order_release);
            }
        }

        // Requires heapMutex_. Preserve the metadata bit for any remaining lazy view.
        void EraseUavShadowAndRefreshMetaLocked(UINT index) noexcept
        {
            if (!EraseUavShadowLocked(index)) {
                return;
            }
            SyncUavShadowCountLocked();
            if (lazyUavSlots_.find(index) == lazyUavSlots_.end() &&
                lazySrvSlots_.find(index) == lazySrvSlots_.end()) {
                ClearMetaBit(index);
            }
        }

        // Full slot replacement, not an upgrade of an existing lazy view.
        // Caller holds the view stripe; the heap lock serializes metadata readers.
        void ClearSlotViewMetadata(UINT index) noexcept;

        static bool IsBindlessReadOnlyShadow(const UavShadowEntry& entry) noexcept
        {
            return entry.readOnly && entry.sourceNativeResource && entry.copyByteSize != 0ull;
        }

        static bool SameBindlessReadOnlyShadow(const UavShadowEntry& a, const UavShadowEntry& b) noexcept
        {
            // The shadow copy consumes both native resources. Rewriting the
            // descriptor with the same copy and projection retains its proof.
            return a.shadowResource.Get() == b.shadowResource.Get() &&
                a.sourceNativeResource.Get() == b.sourceNativeResource.Get() &&
                a.srcByteOffset == b.srcByteOffset && a.copyByteSize == b.copyByteSize &&
                a.projection == b.projection;
        }

        void SetUavShadowLocked(UINT index, UavShadowEntry&& entry)
        {
            const bool added = IsBindlessReadOnlyShadow(entry);
            auto [it, inserted] = uavShadowSlots_.try_emplace(index, std::move(entry));
            const bool previous = !inserted && IsBindlessReadOnlyShadow(it->second);
            const bool changed = added != previous || (added && !SameBindlessReadOnlyShadow(it->second, entry));
            if (!inserted) {
                RetireUavShadowLocked(std::move(it->second.shadowResource));
                it->second = std::move(entry);
            }
            SyncUavShadowCountLocked();
            if (changed) BumpBindlessDirectBufferEpoch(index);
        }

        void SetRawTwinShadowLocked(UINT index, UavShadowEntry&& entry)
        {
            const bool added = IsBindlessReadOnlyShadow(entry);
            auto [it, inserted] = rawTwinShadowSlots_.try_emplace(index, std::move(entry));
            const bool previous = !inserted && IsBindlessReadOnlyShadow(it->second);
            const bool changed = added != previous || (added && !SameBindlessReadOnlyShadow(it->second, entry));
            if (!inserted) {
                RetireUavShadowLocked(std::move(it->second.shadowResource));
                it->second = std::move(entry);
            }
            if (bridgeRawTwinShadowEpoch_ != nullptr) {
                bridgeRawTwinShadowEpoch_->fetch_add(1ull, std::memory_order_release);
            }
            SyncUavShadowCountLocked();
            if (changed) BumpBindlessDirectBufferEpoch(index);
        }

        void SyncLazySlotCountsLocked(bool bumpDirectEpoch = false) noexcept
        {
            const uint32_t newSrv = static_cast<uint32_t>(lazySrvSlots_.size());
            const uint32_t newUav = static_cast<uint32_t>(lazyUavSlots_.size());
            const uint32_t oldSrv = lazySrvCount_.exchange(newSrv, std::memory_order_acq_rel);
            const uint32_t oldUav = lazyUavCount_.exchange(newUav, std::memory_order_acq_rel);
            const int64_t delta = (static_cast<int64_t>(newSrv) + static_cast<int64_t>(newUav)) -
                                  (static_cast<int64_t>(oldSrv) + static_cast<int64_t>(oldUav));
            if (shaderVisibleLazyCounter_ != nullptr && delta != 0) {
                shaderVisibleLazyCounter_->fetch_add(delta, std::memory_order_release);
            }
            lazySlotMutEpoch_.fetch_add(1ull, std::memory_order_release);
            const bool transitionedToNonEmpty =
                (oldSrv == 0u && oldUav == 0u) && (newSrv != 0u || newUav != 0u);
            if ((bumpDirectEpoch || transitionedToNonEmpty) && visibleWorkEpochs_) {
                visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
            }
        }

        bool EnqueueVaRebindDirtySlot(UINT slot, bool bumpDirectEpoch = true) const noexcept
        {
            try {
                std::unique_lock lock(vaRebindDirtyMutex_);
                const UINT wordIdx = slot >> 6u;
                const uint64_t bit = uint64_t{1} << (slot & 63u);
                if (wordIdx < vaRebindDirtyBits_.size()) {
                    if ((vaRebindDirtyBits_[wordIdx] & bit) != 0ull) {
                        if (bumpDirectEpoch && visibleWorkEpochs_) {
                            visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
                        }
                        return true;
                    }
                    vaRebindDirtyBits_[wordIdx] |= bit;
                } else if (slot < LogicalCount()) {
                    const size_t needWords = (static_cast<size_t>(LogicalCount() - 1u) >> 6u) + 1u;
                    if (vaRebindDirtyBits_.size() < needWords) {
                        vaRebindDirtyBits_.resize(needWords, 0ull);
                    }
                    if (wordIdx < vaRebindDirtyBits_.size()) {
                        if ((vaRebindDirtyBits_[wordIdx] & bit) != 0ull) {
                            if (bumpDirectEpoch && visibleWorkEpochs_) {
                                visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
                            }
                            return true;
                        }
                        vaRebindDirtyBits_[wordIdx] |= bit;
                    }
                }
                vaRebindDirtySlots_.push_back(slot);
                vaRebindDirtyCount_.store(
                    static_cast<uint32_t>(vaRebindDirtySlots_.size()), std::memory_order_release);
                if (shaderVisibleVaRebindCounter_ != nullptr) {
                    shaderVisibleVaRebindCounter_->fetch_add(1ull, std::memory_order_release);
                }
                if (bumpDirectEpoch && visibleWorkEpochs_) {
                    visibleWorkEpochs_->directVisiblePendingRawEpoch_.fetch_add(1ull, std::memory_order_release);
                }
                return true;
            } catch (const std::bad_alloc&) {
                return false;
            }
        }

        void DrainVaRebindDirtySlots(std::vector<UINT>& out) const noexcept
        {
            out.clear();
            if (vaRebindDirtyCount_.load(std::memory_order_acquire) == 0u) {
                return;
            }
            std::unique_lock lock(vaRebindDirtyMutex_);
            out.swap(vaRebindDirtySlots_);
            for (const UINT slot : out) {
                const UINT wordIdx = slot >> 6u;
                if (wordIdx < vaRebindDirtyBits_.size()) {
                    vaRebindDirtyBits_[wordIdx] &= ~(uint64_t{1} << (slot & 63u));
                }
            }
            vaRebindDirtyCount_.store(0u, std::memory_order_release);
            if (shaderVisibleVaRebindCounter_ != nullptr && !out.empty()) {
                shaderVisibleVaRebindCounter_->fetch_sub(
                    static_cast<uint64_t>(out.size()), std::memory_order_release);
            }
        }

        std::atomic<uint64_t>* EnsureLastSyncedTokenSigs() const noexcept;

        bool IsDirectCbvSlotPinned(UINT slot) const noexcept
        {
            return directCbvPinTable_ != nullptr && directCbvPinTable_->IsPinned(slot);
        }

        bool IsDirectCbvSlotBound(UINT slot) const noexcept
        {
            if (IsDirectCbvSlotPinned(slot)) return true;
            auto* bits0 = directCbvBoundBitsPtr_[0].load(std::memory_order_acquire);
            auto* bits1 = directCbvBoundBitsPtr_[1].load(std::memory_order_acquire);
            const UINT w = slot >> 6u;
            if (!bits0 || !bits1 || w >= directCbvBoundWords_) {
                // Fail-closed: if the tracking bitmap could not be allocated, conservatively
                // treat the slot as potentially bound so CBV updates use a dynamic lease.
                return true;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            return ((bits0[w].load(std::memory_order_acquire) |
                     bits1[w].load(std::memory_order_acquire)) & bit) != 0ull;
        }

        void MarkDirectCbvSlotBound(UINT slot) const noexcept
        {
            const uint32_t gen = directCbvActiveGen_.load(std::memory_order_acquire) & 1u;
            auto* bits = directCbvBoundBitsPtr_[gen].load(std::memory_order_acquire);
            const UINT w = slot >> 6u;
            if (!bits || w >= directCbvBoundWords_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            if ((bits[w].load(std::memory_order_relaxed) & bit) == 0ull) {
                bits[w].fetch_or(bit, std::memory_order_release);
            }
            if (directCbvGenHasBits_[gen].load(std::memory_order_relaxed) == 0u) {
                directCbvGenHasBits_[gen].store(1u, std::memory_order_release);
            }
        }

        void ClearDirectCbvSlotBound(UINT slot) const noexcept
        {
            const UINT w = slot >> 6u;
            if (w >= directCbvBoundWords_) {
                return;
            }
            const uint64_t bit = uint64_t{1} << (slot & 63u);
            for (uint32_t g = 0u; g < 2u; ++g) {
                if (auto* bits = directCbvBoundBitsPtr_[g].load(std::memory_order_acquire)) {
                    if ((bits[w].load(std::memory_order_relaxed) & bit) != 0ull) {
                        bits[w].fetch_and(~bit, std::memory_order_release);
                    }
                }
            }
        }

        void ClearDirectCbvSlotBoundRange(UINT startSlot, UINT count) const noexcept;

        void ClearDirectCbvBoundGeneration(uint32_t gen) const noexcept;

        void StoreLastSyncedTokenSig(UINT slot, uint64_t sig, bool markCbvBound = false,
                                     bool invalidateMirrorRo = true) const noexcept;

        void StoreLastSyncedTokenSigNoClear(UINT slot, uint64_t sig,
                                            bool invalidateMirrorRo = true) const noexcept;

        void FinalizeLastSyncedTokenNonZeroRange(UINT startSlot, UINT count) const noexcept;

        // Per-64KiB-block RO-guard tracking for placed shader-visible mirror heaps
        // lacking Win32 MEM_WRITE_WATCH (e.g. XMem MEM_MAPPED views): cold clean blocks
        // arm PAGE_READONLY and skip hashing in O(1), while VEH faults restore RW and
        // apply exponential cooldown to hot descriptor pages.
        struct MirrorRoBlockState {
            uint64_t primaryPage = 0ull;
            uint64_t peerPage = 0ull;
            uint64_t aliasSetHash = 0ull;
            uint64_t physicalId = 0ull;
            uint64_t sectionMapEpoch = 0ull;
            uint64_t observedGlobalMapGen = 0ull;
            uint64_t roEpoch = 0ull;
            uint64_t privateAllocBase = 0ull;
            uint64_t secEpochExpectedSum = 0ull;
            uint64_t secEpochMappingGen = 0ull;
            uint32_t pfnSlot = 0xFFFFFFFFu;
            uint32_t secEpochSlotId = 0u;
            uint32_t secEpochFirstChunk = 0u;
            uint32_t secEpochChunkCount = 0u;
            uint8_t aliasCount = 0u;
            uint8_t armed = 0u; // 0 = unarmed, 1 = XMem-mapped RO, 2 = Private RO
            uint8_t quietStreak = 0u;
            uint8_t faultBackoff = 0u;
            uint8_t unarmable = 0u;
            uint8_t hasFailedSubPage = 0u;
            uint8_t hasDeferredSubPage = 0u;
            uint8_t secEpochQueryFailed = 0u;

            void ClearSecEpoch() noexcept
            {
                secEpochExpectedSum = 0ull;
                secEpochMappingGen = 0ull;
                secEpochSlotId = 0u;
                secEpochFirstChunk = 0u;
                secEpochChunkCount = 0u;
                secEpochQueryFailed = 0u;
            }
        };

        struct AtomicRoBlockProof {
            std::atomic<uint64_t> ver{0ull};
            std::atomic<uint64_t> primaryPage{0ull};
            std::atomic<uint64_t> peerPage{0ull};
            std::atomic<uint64_t> roEpoch{0ull};
            std::atomic<uint64_t> privateAllocBase{0ull};
            std::atomic<uint64_t> secEpochExpectedSum{0ull};
            std::atomic<uint64_t> secEpochMappingGen{0ull};
            std::atomic<uint32_t> secEpochSlotId{0u};
            std::atomic<uint32_t> secEpochFirstChunk{0u};
            std::atomic<uint32_t> secEpochChunkCount{0u};
            std::atomic<uint32_t> pfnSlot{0xFFFFFFFFu};
            std::atomic<uint32_t> armedKind{0u};
        };

        void PublishMirrorRoProofsLocked() const noexcept;
        RangeRoProof SnapshotRangeRoProof(UINT startSlot, UINT count) const noexcept;
        bool VerifyRangeRoProof(const RangeRoProof& proof, uint8_t* outFailReason = nullptr) const noexcept;

        void DisarmMirrorRoGuardLocked() const noexcept;

        struct DirectCbvCacheEntry {
            UINT slot = 0u;
            UINT64 titleAddr = 0ull;
            UINT64 cpuAddr = 0ull;
            UINT titleSize = 0u;
            uint64_t prevHash = 0ull;
            uint64_t cpuPage0 = 0ull;
            uint64_t cpuPage1 = 0ull;
            uint8_t singlePage = 0u;
            uint8_t multiPage = 0u;
            uint8_t unreadable = 0u;
        };

        void DisarmCbvRoGuardLocked() const noexcept;

        ScarlettDescriptorBridge* owner_ = nullptr;
        // Guarded by the bridge mutex. The wrapper clears this before destruction.
        d3d12_internal::ScarlettDescriptorHeap* titleOwner_ = nullptr;
        uint64_t heapId_ = 0ull;
        D3D12_DESCRIPTOR_HEAP_TYPE type_{};
        UINT nodeMask_ = 0;
        // CPU aliases, native CPU staging, native shader-visible CPU handles.
        std::array<Range, 3> cpuRanges_{};
        // Xbox GPU aliases cover the logical heap. Native handles cover the host allocation.
        std::array<Range, 2> gpuRanges_{};
        std::shared_ptr<DynamicTablePool> dynamicPool_;
        std::shared_ptr<DirectCbvPinTable> directCbvPinTable_;
        ComPtr<ID3D12DescriptorHeap> nullHeap_;
        D3D12_CPU_DESCRIPTOR_HANDLE nullDescriptor_{};
        ComPtr<ID3D12DescriptorHeap> nullRawHeap_;
        UINT nullRawHeapCount_ = 0u;
        D3D12_CPU_DESCRIPTOR_HANDLE nullRawDescriptor_{};
        UINT rawViewsBase_ = 0u;
        UINT translatedViewHeapLimit_ = 0u;
        ComPtr<ID3D12DescriptorHeap> staging_;
        ComPtr<ID3D12DescriptorHeap> rawTwinStaging_;
        UINT64 rawTwinStagingStart_ = 0ull;
        ComPtr<ID3D12DescriptorHeap> visible_;
        bool mirrorXboxCpu_ = false;
        bool mirrorRangeValidated_ = false;
        mutable descriptor_bridge_detail::StripedHeapMutex heapMutex_;
        std::unique_ptr<std::atomic<uint8_t>[]> initialized_;
        std::vector<std::atomic<uint32_t>> slotEncodedStrides_;
        std::atomic<uint64_t> strideGeneration_{0};
        std::vector<std::atomic<uint64_t>> dirtySlots_;
        std::unique_ptr<std::atomic<uint64_t>[]> dirtySlotsL0Bits_;
        UINT dirtySlotsL0WordCount_ = 0u;
        std::unique_ptr<std::atomic<uint64_t>[]> tableBlockMutGen_;
        UINT tableBlockMutGenCount_ = 0u;
        std::vector<std::atomic<uint64_t>> slotQuickKeys_;
        std::unique_ptr<NativeViewStripe[]> viewStripes_;

        // The direct prefix is live until queue admission. Share unchanged
        // pages between submissions rather than walking the descriptor heap.
        // Each group indexes 64 pages of 64 slots. Only occupied pages own
        // storage, and only the current generation is cached on the heap.
        using TexturePage = std::vector<std::shared_ptr<const NativeView>>;
        using TextureGroup = std::vector<std::shared_ptr<const TexturePage>>;
        struct DirectTextureGroup {
            uint64_t livePages = 0;
            std::array<uint64_t, 64> liveSlots{};
            std::array<std::shared_ptr<const TexturePage>, 64> pages{};
            std::shared_ptr<const TextureGroup> published;
        };
        std::vector<DirectTextureGroup> directTextureGroups_;
        std::mutex directTextureMutex_;
        ComPtr<IUnknown> directTextureSnapshot_;
        UINT directTextureCount_ = 0;
        std::atomic<UINT64> directTextureUavEpoch_{1ull};
        void UpdateDirectTextureSlot(UINT index, bool present) noexcept;
        UINT initializedCount_ = 0;
        std::unique_ptr<std::atomic<uint64_t>[]> metaBits_;
        UINT metaWordCount_ = 0;
        std::vector<ClearMetadata> clearViews_;
        std::unordered_map<UINT, UavShadowEntry> uavShadowSlots_;
        std::unordered_map<UINT, UavShadowEntry> rawTwinShadowSlots_;
        std::atomic<uint32_t> uavShadowCount_{0};
        std::atomic<int64_t>* bridgeUavShadowCounter_ = nullptr;
        std::atomic<uint64_t>* bridgeRawTwinShadowEpoch_ = nullptr;
        // Keep recently replaced/erased UAV shadow resources alive across in-flight frames
        // so overwriting a descriptor slot never destroys a resource mid-GPU execution.
        std::array<ComPtr<ID3D12Resource>, kMaxRetiredUavShadows> retiredUavShadows_{};
        uint32_t retiredUavShadowCursor_ = 0u;
        static constexpr size_t kMaxRetiredCbvSnapshots = 256u;
        mutable std::mutex retiredCbvMutex_;
        mutable std::array<CbvSnapshotPtr, kMaxRetiredCbvSnapshots> retiredCbvSnapshots_{};
        mutable uint32_t retiredCbvSnapshotCursor_ = 0u;
        mutable std::atomic<uint32_t> directTitleCbvCount_{0u};
        mutable std::atomic<uint64_t> directTitleCbvTopologyEpoch_{1ull};
        void RetireCbvSnapshot(CbvSnapshotPtr oldSnapshot) const noexcept
        {
            if (!oldSnapshot) return;
            CbvSnapshotPtr evicted;
            {
                std::lock_guard<std::mutex> lock(retiredCbvMutex_);
                const uint32_t idx = retiredCbvSnapshotCursor_ % static_cast<uint32_t>(kMaxRetiredCbvSnapshots);
                ++retiredCbvSnapshotCursor_;
                evicted = std::move(retiredCbvSnapshots_[idx]);
                retiredCbvSnapshots_[idx] = std::move(oldSnapshot);
            }
            evicted.reset();
        }
        std::unordered_map<UINT, LazyUavSlot> lazyUavSlots_;
        std::atomic<uint32_t> lazyUavCount_{0};
        std::unordered_map<UINT, LazySrvSlot> lazySrvSlots_;
        std::atomic<uint32_t> lazySrvCount_{0};
        mutable std::atomic<uint64_t> lazySlotMutEpoch_{1ull};
        mutable std::atomic<uint64_t> lastCheckedLazyMatCount_{UINT64_MAX};
        mutable std::atomic<uint64_t> lastCheckedLazySlotEpoch_{0ull};
        static constexpr uint32_t kLiveStrideTableDwords = stride_layout::slots;
        mutable std::mutex liveStrideMutex_;
        mutable ComPtr<ID3D12Resource> liveStrideBuffer_;
        mutable std::atomic<uint32_t*> liveStrideMapped_{nullptr};
        static constexpr uint32_t kLiveViewAddressEntries = stride_layout::viewAddressEntries;
        static constexpr uint32_t kLiveViewAddressDirectCountEntry = stride_layout::viewAddressDirectCountEntry;
        mutable std::mutex liveViewAddressMutex_;
        mutable ComPtr<ID3D12Resource> liveViewAddressBuffer_;
        mutable std::atomic<uint64_t*> liveViewAddressMapped_{nullptr};
        mutable std::atomic<bool> liveViewAddressReady_{false};
        mutable std::mutex lastSyncedSigMutex_;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> lastSyncedTokenSig_;
        mutable std::atomic<std::atomic<uint64_t>*> lastSyncedTokenSigPtr_{nullptr};
        mutable UINT lastSyncedTokenSigCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> lastSyncedTokenNonZeroBits_;
        mutable std::atomic<std::atomic<uint64_t>*> lastSyncedTokenNonZeroBitsPtr_{nullptr};
        mutable UINT lastSyncedTokenNonZeroWords_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> directCbvBoundBits_[2]{};
        mutable std::atomic<std::atomic<uint64_t>*> directCbvBoundBitsPtr_[2]{};
        mutable std::atomic<uint8_t> directCbvGenHasBits_[2]{};
        mutable std::atomic<uint32_t> directCbvActiveGen_{0u};
        mutable UINT directCbvBoundWords_ = 0u;
        mutable std::atomic<UINT> bindlessSyncCursor_{0u};
        mutable std::atomic<uint64_t> lastFailedRetryEpoch_{0ull};
        mutable std::atomic<uint64_t> lastFailedRetryGlobalClearEpoch_{0ull};
        mutable std::atomic<LONGLONG> lastTopoFailedRetryQpc_{0LL};
        mutable std::atomic<uint64_t> lastStreamFailedRetryEpoch_{0ull};
        mutable std::atomic<LONGLONG> lastStreamFailedRetryQpc_{0LL};
        mutable std::atomic<LONGLONG> lastBindlessRollingScanQpc_{0LL};
        mutable std::unique_ptr<std::atomic<uint64_t>[]> rollingPageHashes_;
        mutable std::atomic<std::atomic<uint64_t>*> rollingPageHashesPtr_{nullptr};
        mutable UINT rollingPageHashCount_ = 0u;
        mutable std::mutex mirrorWatchMutex_;
        mutable std::atomic<bool> mirrorWatchNeedsRescan_{false};
        mutable std::mutex mirrorRoMutex_;
        mutable uint64_t mirrorRoBasePage_ = 0ull;
        mutable uint64_t mirrorRoCheckedGlobalClearEpoch_ = 0ull;
        mutable uint64_t mirrorRoVerifiedXmemGen_ = 0ull;
        mutable uint64_t mirrorRoLastFaultSeq_ = 0ull;
        mutable uint64_t mirrorRoFirstArmedPage_ = 0ull;
        mutable uint64_t mirrorRoLastArmedPage_ = 0ull;
        mutable uint64_t mirrorRoPeerFirstPage_ = 0ull;
        mutable uint64_t mirrorRoPeerLastPage_ = 0ull;
        mutable uint64_t mirrorRoArmedCount_ = 0ull;
        mutable std::atomic<uint64_t> mirrorRoSigClearEpoch_{0ull};
        mutable uint64_t mirrorRoObservedSigClearEpoch_ = 0ull;
        mutable std::vector<MirrorRoBlockState> mirrorRoBlocks_;
        mutable std::vector<UINT> mirrorRoUnarmedIndices_;
        mutable std::vector<UINT> mirrorRoArmedFailIndices_;
        mutable std::vector<UINT> mirrorRoArmedDefIndices_;
        mutable bool mirrorRoSummaryValid_ = false;
        mutable bool mirrorRoWholeEpochFailed_ = false;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> mirrorRoForceDirtyBits_;
        mutable std::atomic<std::atomic<uint64_t>*> mirrorRoForceDirtyBitsPtr_{nullptr};
        mutable UINT mirrorRoForceDirtyWords_ = 0u;
        mutable std::atomic<uint64_t> mirrorRoDisarmEpoch_{2ull};
        mutable std::atomic<uint64_t> mirrorRoBasePageAtomic_{0ull};
        mutable std::atomic<UINT> mirrorRoBlockCountAtomic_{0u};
        mutable std::unique_ptr<AtomicRoBlockProof[]> mirrorRoProofs_;
        mutable UINT mirrorRoProofsCapacity_ = 0u;
        mutable std::vector<std::unique_ptr<AtomicRoBlockProof[]>> retiredMirrorRoProofs_;
        mutable std::atomic<AtomicRoBlockProof*> mirrorRoProofsPtr_{nullptr};
        mutable std::mutex cbvRoMutex_;
        mutable std::vector<DirectCbvCacheEntry> cbvSlotCache_;
        mutable std::vector<UINT> cbvUnarmedSlotIndices_;
        mutable uint64_t cbvSlotCacheTopologyEpoch_ = 0ull;
        mutable uint64_t cbvSlotCacheXmemGen_ = 0ull;
        mutable std::unordered_map<uint64_t, MirrorRoBlockState> cbvRoPages_;
        mutable uint64_t cbvRoLastFaultSeq_ = 0ull;
        mutable uint64_t cbvRoVerifiedXmemGen_ = 0ull;
        mutable uint64_t cbvRoFirstArmedPage_ = 0ull;
        mutable uint64_t cbvRoLastArmedPage_ = 0ull;
        mutable uint64_t cbvRoPeerFirstPage_ = 0ull;
        mutable uint64_t cbvRoPeerLastPage_ = 0ull;
        mutable uint64_t cbvRoArmedCount_ = 0ull;
        mutable uint64_t cbvRoXmemArmedCount_ = 0ull;
        mutable std::atomic<uint32_t> cbvRoActiveFlag_{0u};
        mutable std::atomic<uint64_t> lastEmptyDefDrainEpoch_{0ull};
        mutable std::atomic<uint64_t> lastEmptyDefDrainEvictEpoch_{0ull};
        mutable std::atomic<uint64_t> lastEmptyDefDrainCount_{0ull};
        mutable std::atomic<LONGLONG> lastEmptyDefDrainQpc_{0LL};
        mutable std::atomic<uint64_t> samplerMirrorHash0_{0ull};
        mutable std::atomic<uint64_t> samplerMirrorHash1_{0ull};
        mutable std::atomic<UINT> samplerMirrorHashSlots_{0u};
        mutable std::atomic<uint32_t> clearViewCount_{0u};
        mutable std::mutex pendingRawPageAllocMutex_;
        mutable std::unique_ptr<std::atomic<PendingRawSlot*>[]> pendingRawPages_;
        UINT pendingRawPageCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> pendingRawDirtyBits_;
        UINT pendingRawDirtyWordCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> pendingRawDirtyL0Bits_;
        UINT pendingRawDirtyL0WordCount_ = 0u;
        uint8_t pendingDirtyPad0_[56]{};
        mutable std::atomic<uint64_t> pendingRawDirtyCount_{0ull};
        uint8_t pendingDirtyPad1_[56]{};
        mutable std::atomic<uint64_t> directVisiblePendingRawDirtyCount_{0ull};
        uint8_t pendingDirtyPad2_[56]{};
        std::atomic<uint64_t>* shaderVisibleDirtyCounter_ = nullptr;
        mutable std::atomic<uint64_t> directVisibleDirtyCount_{0ull};
        std::atomic<uint64_t>* shaderVisibleDirectDirtyCounter_ = nullptr;
        std::atomic<uint64_t>* shaderVisibleVaRebindCounter_ = nullptr;
        std::atomic<int64_t>* shaderVisibleLazyCounter_ = nullptr;
        // Observations retain just these counters, so a lock-free read can
        // race heap unregistration without retaining the heap or native COM objects.
        struct VisibleWorkEpochs {
            std::atomic<uint64_t> directVisiblePendingRawEpoch_{1ull};
            std::atomic<uint64_t> materializedGen_{1ull};
            BindlessDirectBufferState bindless;
        };
        std::shared_ptr<VisibleWorkEpochs> visibleWorkEpochs_;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexPendingBits_;
        UINT deferredTexPendingWordCount_ = 0u;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexPendingL0Bits_;
        UINT deferredTexPendingL0WordCount_ = 0u;
        mutable std::atomic<uint64_t> deferredTexPendingCount_{0ull};
        mutable std::atomic<UINT> deferredTexDrainCursor_{0u};
        std::atomic<uint64_t>* shaderVisibleDeferredTexCounter_ = nullptr;
        mutable std::mutex deferredTexNoAccessAllocMutex_;
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexNoAccessBits_;
        mutable std::atomic<std::atomic<uint64_t>*> deferredTexNoAccessBitsPtr_{nullptr};
        mutable std::unique_ptr<std::atomic<uint64_t>[]> deferredTexNoAccessL0Bits_;
        mutable std::atomic<std::atomic<uint64_t>*> deferredTexNoAccessL0BitsPtr_{nullptr};
        mutable UINT deferredTexNoAccessWordCount_ = 0u;
        mutable UINT deferredTexNoAccessL0WordCount_ = 0u;
        mutable std::atomic<uint64_t> deferredTexNoAccessCount_{0ull};
        mutable std::atomic<UINT> deferredTexNoAccessCursor_{0u};
        mutable std::atomic<uint64_t> lastNoAccessRetryEpoch_{0ull};
        mutable std::atomic<LONGLONG> lastNoAccessRetryQpc_{0LL};
        std::atomic<uint64_t>* shaderVisibleDeferredTexNoAccessCounter_ = nullptr;
        mutable std::unique_ptr<PendingStripe[]> pendingRawStripes_;
        static_assert(kNativeViewStripeCount % 64u == 0u);
        std::array<std::atomic<uint64_t>, kNativeViewStripeCount / 64u> directBufferSrvStripes_{};
        mutable descriptor_bridge_detail::SrwLock vaRebindDirtyMutex_;
        mutable std::vector<UINT> vaRebindDirtySlots_;
        mutable std::vector<uint64_t> vaRebindDirtyBits_;
        mutable std::atomic<uint32_t> vaRebindDirtyCount_{0u};
        mutable std::atomic<uint32_t> vaRebindInFlight_{0u};

        void BumpBindlessDirectBufferEpoch(UINT slot) const noexcept
        {
            if (visibleWorkEpochs_ && slot < DirectVisibleCount()) {
                visibleWorkEpochs_->bindless.structureEpoch.fetch_add(1ull, std::memory_order_release);
            }
        }

        void UpdateDirectBufferSrvStripeLocked(UINT slot, NativeViewStripe& stripe, bool added) noexcept
        {
            const UINT stripeIndex = slot & (kNativeViewStripeCount - 1u);
            const uint64_t bit = uint64_t{1} << (stripeIndex % 64u);
            auto& mask = directBufferSrvStripes_[stripeIndex / 64u];
            if (added) {
                try {
                    stripe.bufferSrvSlots.push_back(slot);
                } catch (const std::bad_alloc&) {
                    // The count preserves exact coverage. Readers can walk the stripe if the index is incomplete.
                }
                if (++stripe.bufferSrvCount == 1u) mask.fetch_or(bit, std::memory_order_release);
            } else {
                if (const auto found = std::find(stripe.bufferSrvSlots.begin(), stripe.bufferSrvSlots.end(), slot);
                    found != stripe.bufferSrvSlots.end()) {
                    *found = stripe.bufferSrvSlots.back();
                    stripe.bufferSrvSlots.pop_back();
                }
                if (--stripe.bufferSrvCount == 0u) mask.fetch_and(~bit, std::memory_order_release);
            }
            BumpBindlessDirectBufferEpoch(slot);
        }
    };

    // A private SRV decoder must also resolve the Xbox resource reference to a
    // real desktop resource. A null resource with an explicit native desc is valid.
    struct NativeSrv {
        ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        bool useDefaultDesc = false;
    };
    using DecodeSampler = HRESULT (*)(void*, const void*, D3D12_SAMPLER_DESC&);

    explicit ScarlettDescriptorBridge(
        ID3D12Device* device, std::shared_ptr<const ScarlettResourceAddressRegistry> resourceRegistry = {});

    void SetCpuCopyMirrorEnabled(bool enabled) noexcept
    {
        if (enabled) {
            if (!EnsureCpuMirrorStore()) {
                return;
            }
            cpuCopyMirrorEnabled_.store(true, std::memory_order_release);
        } else {
            cpuCopyMirrorEnabled_.store(false, std::memory_order_release);
            ClearOverflowDescriptorCache();
        }
        directMirrorCacheEpoch_.fetch_add(1ull, std::memory_order_release);
    }

    // A successful Present closes the opportunity to use last frame's pins.
    // Headless callers keep the usual active-lease sharing behavior.
    void AdvanceRetainedTableFrame() noexcept;

    bool CpuCopyMirrorEnabled() const noexcept
    {
        return cpuCopyMirrorEnabled_.load(std::memory_order_acquire);
    }

    uint64_t DirectMirrorCacheEpoch() const noexcept
    {
        return directMirrorCacheEpoch_.load(std::memory_order_acquire);
    }

    struct MirrorMetadataVersion {
        uint64_t mirror;
        uint64_t topology;
        uint64_t records;
        uint64_t history;
        uint64_t heaps;
        bool operator==(const MirrorMetadataVersion&) const noexcept = default;
    };

    struct MirrorEpochSnapshot {
        uint64_t directMirror = 0ull;
        uint64_t vaInvalidation = 0ull;
        uint64_t recordEvict = 0ull;
        uint64_t deferredTexEvict = 0ull;
        uint64_t vaTopology = 0ull;
    };

    MirrorEpochSnapshot SnapshotMirrorEpochs() const noexcept
    {
        return {
            directMirrorCacheEpoch_.load(std::memory_order_acquire),
            vaInvalidationEpoch_.load(std::memory_order_acquire),
            cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire),
            deferredTexEvictEpoch_.load(std::memory_order_acquire),
            vaTopologyEpoch_.load(std::memory_order_acquire)
        };
    }

    MirrorMetadataVersion ReadMirrorMetadataVersion() const noexcept
    {
        // Decouple buffer-refresh metadata memo from global vaTopologyEpoch_ so
        // unrelated texture registrations do not flush buffer UMA table plans.
        // Concrete/deferred VA overlaps bump vaInvalidationEpoch_, and buffer
        // registrations bump ScarlettResourceAddressRegistry::BufferMutationEpoch().
        return {DirectMirrorCacheEpoch(), vaInvalidationEpoch_.load(std::memory_order_acquire),
                cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire),
                pendingRawHistory_.RecycledCount() ^
                    SplitMix64(pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire)),
                descriptor_bridge_detail::HeapGeneration()};
    }

    // Per-shard validation helpers for P02-B TableResourceAccessSummary consumption
    // (avoids global vaInvalidationEpoch / recordEvictEpoch / mirrorHistoryVersion cliffs).
    bool AreLeasePendingVaShardsCurrent(
        const DynamicTableLease& lease,
        UINT expectedPendingRawCount) const noexcept;

    [[nodiscard]] bool IsAccessSummaryMirrorCurrent(
        const DynamicTableLease* lease,
        const d3d12_internal::TableResourceAccessSummary& summary) const noexcept;

    // Certifies Contract B (R142): that a lease's TableResourceAccessSummary still reflects
    // current title UMA texture sources (not merely immutable published lease views or buffer SRV
    // record guards). Rejects lazy/deferred/unresolved/retired lease state and any texture record,
    // direct-mirror, deferred-tex, VA-invalidation, VA-topology, or registry TextureMutationEpoch change.
    [[nodiscard]] bool IsAccessSummaryTextureSourceCurrent(
        const DynamicTableLease* lease,
        const d3d12_internal::TableResourceAccessSummary& summary,
        uint64_t currentRegistryTexEpoch,
        bool hasRegistry) const noexcept;

    void SetCbvRestageCallback(CbvRestageFn fn, void* context) noexcept
    {
        std::unique_lock lock(cbvRestageLock_);
        cbvRestageCtx_ = context;
        cbvRestageFn_.store(fn, std::memory_order_release);
        if (!fn) {
            SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
    }

    void SetDeferredUmaTexMaterializeCallback(DeferredUmaTexMaterializeFn fn, void* context) noexcept
    {
        std::unique_lock lock(deferredTexMatLock_);
        deferredTexMatCtx_ = context;
        deferredTexMatFn_.store(fn, std::memory_order_release);
        if (!fn) {
            SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
    }

    void SetPendingRawMaterializeCallback(PendingRawMaterializeFn fn, void* context) noexcept
    {
        std::unique_lock lock(pendingRawMatLock_);
        pendingRawMatCtx_ = fn ? context : nullptr;
        pendingRawMatFn_.store(fn, std::memory_order_release);
    }

    void SetBindlessBufferUmaFilterCallback(BindlessBufferUmaFilterFn fn, void* context) noexcept
    {
        std::unique_lock lock(bindlessBufFilterLock_);
        bindlessBufFilterCtx_ = fn ? context : nullptr;
        bindlessBufFilterFn_.store(fn, std::memory_order_release);
    }

    void TrackDirectCbvSubmittedFence(ID3D12Fence* fence, UINT64 value) const noexcept;

    void RetireCompletedDirectCbvBounds(bool allowFlip = false) const noexcept;

    bool HasPendingRawMaterializeCallback() const noexcept
    {
        return pendingRawMatFn_.load(std::memory_order_acquire) != nullptr;
    }

    CpuMirrorStats GetCpuMirrorStats() const noexcept;
    size_t FormatFastReuseDiagSummary(char* buf, size_t cap) const noexcept;
    struct DescriptorPoolTelemetry {
        UINT64 heapId = 0ull;
        UINT baseSlot = 0u;
        D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        DynamicTablePool::Telemetry pool;
    };
    std::vector<DescriptorPoolTelemetry> SnapshotDescriptorPools() const;

    void ForgetMirroredResource(
        ID3D12Resource* resource,
        bool allowComDeref = true,
        bool enqueueRebind = true) noexcept;
    void ForgetRetiredBufferProjection(UINT64 token) noexcept;
    // O(1) leaf-locked query of live NativeView slots referencing `resource` across all
    // descriptor heaps (direct-visible slots < DirectVisibleCount() and total slots),
    // excluding stale CpuMirrorRecordStore COM refs.
    void QueryLiveNativeViewCounts(
        const ID3D12Resource* resource,
        uint32_t& outDirectCount,
        uint32_t& outTotalCount) const noexcept;
    // Purges live views whose backing overlaps an unreadable UMA range or a retired
    // sparse piece. Submission leases retain their existing GPU ownership.
    UINT PurgeUnmappedNativeViews(
        const std::pair<UINT64, UINT64>* ranges,
        size_t count) noexcept;

    // Coalesces descriptor cache epoch bumps across bulk eviction/purge loops
    // (e.g. TrimKeptTexturesToBudget) to at most +1 per batch instead of +1 per texture.
    class ScopedEvictionEpochBatch final {
    public:
        ScopedEvictionEpochBatch() noexcept { ++CurrentThreadEvictionEpochBatch().depth; }
        ~ScopedEvictionEpochBatch() noexcept
        {
            auto& b = CurrentThreadEvictionEpochBatch();
            if (b.depth > 0u && --b.depth == 0u) {
                b.Flush();
            }
        }
        ScopedEvictionEpochBatch(const ScopedEvictionEpochBatch&) = delete;
        ScopedEvictionEpochBatch& operator=(const ScopedEvictionEpochBatch&) = delete;
    };

    bool RecordUavShadowPreSync(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr,
        bool* outClobberedComputeAndHeaps = nullptr,
        std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates = {},
        bool* pipelineStatisticsConflict = nullptr) const noexcept;

    bool RecordUavShadowPostSync(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr,
        bool* outClobberedGraphicsAndHeaps = nullptr,
        std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates = {},
        bool avoidDepthDraw = false,
        bool* pipelineStatisticsConflict = nullptr,
        std::span<const WritableBufferRange> clearBufferRanges = {}) const noexcept;

    UINT RecordUavShadowPreSync(
        ID3D12GraphicsCommandList* list,
        const DynamicTableLease* lease,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr) const noexcept;

    UINT RecordUavShadowPostSync(
        ID3D12GraphicsCommandList* list,
        const DynamicTableLease* lease,
        D3D12_RESOURCE_STATES sourceCurrentState = D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATES shadowCurrentState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive = nullptr,
        bool* outClobberedGraphicsAndHeaps = nullptr) const noexcept;

    UINT CollectUavShadowsForGpuRange(
        D3D12_GPU_DESCRIPTOR_HANDLE tableGpu,
        UINT count,
        std::vector<UavShadowEntry>& outEntries) const noexcept;

    uint64_t RawTwinShadowEpoch() const noexcept
    {
        return rawTwinShadowEpoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] HRESULT CollectDirectBindlessReadOnlyBufferShadows(
        ID3D12DescriptorHeap* visibleHeap,
        std::vector<UavShadowEntry>& outEntries) const noexcept;

    UINT NotifyTitleVaResourceCreated(
        UINT64 titleVa,
        UINT64 titleSizeBytes = 0ull,
        bool skipRegistryMutationNotify = false) noexcept;

    // One maintenance publication boundary: strictly increasing, unique VA
    // points. Preserve exact slot checks and sweep the template caches once.
    UINT NotifyTitleVaResourcesCreated(std::span<const UINT64> sortedTitleVas) noexcept;

    // Leaf-only VA mutation notification invoked by ScarlettResourceAddressRegistry
    // under its write lock on Register/RegisterLazy/AttachNative/Unregister/Clear.
    // Acquires only pendingRawVaShards_ (strict leaf locks)
    // so registry-only VA changes and unregistrations linearize with PendingRaw decodes.
    void NotifyRegistryVaMutated(
        UINT64 titleVa, UINT64 titleSizeBytes = 0ull, bool isClear = false) const noexcept;

    ~ScarlettDescriptorBridge() noexcept;

    void SetTranslatedHeapLayout(UINT viewHeapLimit, UINT rawViewsBase) noexcept;

    UINT TranslatedViewHeapLimit() const noexcept
    {
        return translatedViewHeapLimit_.load(std::memory_order_acquire);
    }

    UINT TranslatedRawViewsBase() const noexcept
    {
        return translatedRawViewsBase_.load(std::memory_order_acquire);
    }

    HRESULT CreateHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options,
                       std::unique_ptr<Heap>& out);

    HRESULT ResolveCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count,
                       D3D12_CPU_DESCRIPTOR_HANDLE& out, bool requireInitialized = false) const;

    HRESULT ResolveGpu(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                       ID3D12DescriptorHeap** outVisibleHeap = nullptr,
                       bool requireInitialized = false) const;

    ID3D12Resource* AcquireLiveStrideBufferForNativeHeap(ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept;
    bool PrepareDirectSamplers(ID3D12DescriptorHeap* visible,
        std::span<const translated_shader_cache::NativeSamplerUse> slots) const;
    // Four bits per sampler. Missing/out-of-heap entries have no valid
    // class and are rejected only if a live lane actually selects them.
    using SamplerClasses = std::array<UINT,D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE/8>;
    bool SnapshotSamplerClasses(ID3D12DescriptorHeap* visible, SamplerClasses& classes) const;

    // The HWRT snapshot owns the resources and proves the buffer extents.
    // Keep that snapshot alive along with the returned descriptor lease.
    ComPtr<DynamicTableLease> LeaseHwRtGeometryViews(
        ID3D12DescriptorHeap* nativeVisibleHeap,
        std::span<const hwrt::NativeBlasGeometryView> views) const noexcept;
    ComPtr<DynamicTableLease> LeaseHwRtTlasViews(
        ID3D12DescriptorHeap* nativeVisibleHeap,
        std::span<const D3D12_GPU_VIRTUAL_ADDRESS> addresses) const noexcept;

    ID3D12Resource* AcquireLiveViewAddressBufferForNativeHeap(
        ID3D12DescriptorHeap* nativeVisibleHeap) const noexcept;

    static ComPtr<ID3D12Resource> AcquireLiveViewAddressBufferByNativeHeap(
        ID3D12DescriptorHeap* nativeVisibleHeap) noexcept;

    static uint64_t ComputeResourceViewTitleVa(
        ID3D12Resource* res,
        bool unordered,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* srv,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav,
        const ScarlettResourceAddressRegistry* resourceRegistry = nullptr) noexcept;

    static uint64_t ComputeNativeViewTitleVa(
        const NativeView& view,
        const ScarlettResourceAddressRegistry* resourceRegistry = nullptr) noexcept;

    // Reserves a persistent contiguous slice inside a shader-visible CBV_SRV_UAV
    // heap's dynamic pool (used by ScarlettTranslatedPageDirectory for SLOT_MEMORY).
    HRESULT AllocateReservedHeapRun(
        ID3D12DescriptorHeap* visibleHeap,
        UINT slotCount,
        D3D12_CPU_DESCRIPTOR_HANDLE& outCpuStart,
        UINT& outIncrement,
        UINT& outBaseSlot,
        ComPtr<IUnknown>& outKeepAlive) const noexcept;

    HRESULT ResolveGpuSlot(UINT64 handle, UINT count, D3D12_GPU_DESCRIPTOR_HANDLE& out,
                           ID3D12DescriptorHeap** outVisibleHeap,
                           UINT* outHeapIndex,
                           D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                           bool requireInitialized = false) const;

    // Resolves a title GPU descriptor table handle for translated Compute/Graphics shaders.
    // Direct-visible tables materialize any deferred staging slots and return with 0 copies
    // and a null lease. Overflow or boundary-straddling CBV_SRV_UAV tables on capped visible
    // heaps (e.g. 1,245,184 logical slots on a 1,000,000-slot host heap) copy into a leased
    // dynamic slice [dynamicBase .. VisibleCount()-2], preserving clamp slot VisibleCount()-1,
    // copying encoded buffer strides into liveStrideMapped_, and returning a fence-retirable
    // DynamicTableLease that scrubs the slice back to NULL descriptors upon release.
    // outResolvedCount receives the actual bound span on success and zero on failure.
    // A direct span can end at the logical heap tail or the direct-visible boundary.
    // preScannedTokens is an optional snapshot of the mirror tokens for
    // [titleHandle, titleHandle + count) in slot order, already read by the
    // caller for the same table. It is used only when it fully covers the
    // clamped table span; the empty default preserves the fresh-read path.
    // All mutation-stamp, epoch, RO-proof and CBV re-verification downstream
    // of the token read/compare still runs unchanged.
    // reuseOnly=true permits reusing an existing lease only: no
    // materialization, staging, or new allocation, and a miss returns
    // DXGI_ERROR_NOT_FOUND. Other failures keep their original propagation
    // and are not downgraded to a miss.
    // initialSnapshotStamp, when supplied, was sampled by the caller before
    // reading preScannedTokens; a mismatch at trust time discards the
    // snapshot in favour of a fresh read.
    // Samples the mutation stamp for [titleHandle, +count) before the caller
    // scans those tokens, so writes between scan and resolve are detected.
    [[nodiscard]] bool TrySnapshotTableMutationStamp(
        UINT64 titleHandle, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type,
        TableMutationStamp& outStamp) const noexcept;
    HRESULT ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
                                         D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
                                         ID3D12DescriptorHeap** outVisibleHeap,
                                         UINT* outHeapIndex,
                                         D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                                         ComPtr<DynamicTableLease>* outLease,
                                         bool requireFullSpan = false,
                                         bool requireCbvSnapshot = false,
                                         std::span<const uint32_t> halfViewRelSlots = {},
                                         UINT* outResolvedCount = nullptr,
                                         std::span<const CpuMirrorToken> preScannedTokens = {},
                                         bool reuseOnly = false,
                                         const TableMutationStamp* initialSnapshotStamp = nullptr) const noexcept;

    HRESULT ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
        D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ID3D12DescriptorHeap** outVisibleHeap,
        UINT* outHeapIndex, D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
        ComPtr<DynamicTableLease>* outLease, bool requireFullSpan, bool requireCbvSnapshot,
        std::span<const uint32_t> halfViewRelSlots, UINT* outResolvedCount,
        UINT minimumSpan, uint8_t rawUavDwordMask = 0u,
        std::span<const CpuMirrorToken> preScannedTokens = {},
        bool reuseOnly = false,
        const TableMutationStamp* initialSnapshotStamp = nullptr) const noexcept;

    // Allocate from the same non-title heap region used by translated tables.
    // The command list and its submission fence retain the returned lease.
    HRESULT CreateTranslatedRawRootView(ID3D12DescriptorHeap* visibleHeap,
        ID3D12Resource* resource, UINT64 offset, UINT64 bytes, bool unordered,
        D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ComPtr<DynamicTableLease>& outLease,
        UINT* outByteBias = nullptr, bool allowUnalignedBias = true) const noexcept;

    // Lock-free O(1) epoch bumped whenever a direct-visible buffer SRV or read-only
    // buffer shadow is newly registered/updated on visibleHeap.
    uint64_t BindlessDirectBufferEpoch(ID3D12DescriptorHeap* visibleHeap) const noexcept;
    std::pair<uint64_t, uint64_t> BindlessDirectBufferGeneration(ID3D12DescriptorHeap* visibleHeap) const noexcept;
    std::shared_ptr<const BindlessDirectBufferState> AcquireBindlessDirectBufferState(
        ID3D12DescriptorHeap* visibleHeap) const noexcept;

    // Collects the live direct buffer candidates without publishing readiness for
    // any recording. Each recorder must register its own deferred UMA dependencies.
    HRESULT CollectDirectBufferSrvViews(
        ID3D12DescriptorHeap* visibleHeap,
        std::vector<DirectBufferSrvEntry>& outEntries) const noexcept;

    struct MirroredHeapSubmissionSyncOptions {
        QueryWriteWatchFn queryWriteWatch = nullptr;
        HasWriteWatchFn hasWriteWatch = nullptr;
        bool allowDeferredUmaTex = true;
        std::span<ID3D12DescriptorHeap* const> touchedVisibleHeaps{};
        bool syncAllWhenEmpty = true;
        bool drainBackgroundTextureUpgrades = true;
    };

    UINT SyncTouchedMirroredHeapsForSubmission(
        const MirroredHeapSubmissionSyncOptions& options) const noexcept;

    // Write-time zero-decode staging for WriteShaderResourceViewX (0x230) and
    // WriteUnorderedAccessViewX (0x238). Records the raw Scarlett descriptor bytes into the
    // heap's paged slot array, sets the per-heap AtomicU64 dirty bit, and stamps a 32-byte
    // PendingRaw CpuMirrorToken into mirrored Xbox CPU memory so raw CPU memcpy copies
    // remain resolvable even if this source slot is later overwritten.
    HRESULT StagePendingRawWrite(SIZE_T destination,
                                 bool isUav,
                                 const void* resBytes,
                                 uint8_t resLen,
                                 const void* viewBytes,
                                 uint8_t viewLen,
                                 uint64_t* outSeq = nullptr,
                                 bool* outDeduplicated = nullptr) noexcept;

    UINT EnsureGpuRangeMaterialized(UINT64 gpuHandle, UINT count) const noexcept;

    bool HasAnyShaderVisiblePendingRawDirty() const noexcept
    {
        return shaderVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull;
    }

    bool HasAnyShaderVisibleDirectWork() const noexcept
    {
        return shaderVisiblePendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull ||
               shaderVisibleVaRebindDirtyCount_.load(std::memory_order_acquire) != 0ull ||
               shaderVisibleDirectDirtyCount_.load(std::memory_order_acquire) != 0ull ||
               shaderVisibleLazyCount_.load(std::memory_order_acquire) > 0;
    }

    bool HasAnyShaderVisibleDeferredTexPending() const noexcept
    {
        return shaderVisibleDeferredTexPendingCount_.load(std::memory_order_acquire) != 0ull;
    }

    bool HasAnyShaderVisibleDeferredTexNoAccess() const noexcept
    {
        return shaderVisibleDeferredTexNoAccessCount_.load(std::memory_order_acquire) != 0ull;
    }

    UINT MaterializeDirtyForVisibleHeap(ID3D12DescriptorHeap* visibleHeap) const noexcept;

    void SetTitleHeapOwner(Heap& heap, d3d12_internal::ScarlettDescriptorHeap* owner) noexcept;
    ComPtr<IUnknown> AcquireTitleHeapOwner(ID3D12DescriptorHeap* visibleHeap) const noexcept;

    struct DirectTextureUav {
        ComPtr<ID3D12Resource> resource;
        UINT mip = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        bool overlapsSrv = false;
    };
    [[nodiscard]] HRESULT SnapshotDirectTextureUavs(ID3D12DescriptorHeap* visibleHeap,
        std::vector<DirectTextureUav>& views, UINT64& epoch) const noexcept;
    // The caller holds TryLockDescriptorPublication through enqueue.
    [[nodiscard]] bool DirectTextureUavsCurrent(ID3D12DescriptorHeap* visibleHeap,
        UINT64 epoch) const noexcept;

    // The queue must hold this lock from slot inspection through native enqueue.
    // Never wait for bridge writers while holding the native queue lock.
    auto TryLockDescriptorPublication() const noexcept
    {
        return std::unique_lock(mutex_, std::try_to_lock);
    }
    [[nodiscard]] HRESULT AppendDirectHeapTextureReferences(
        ID3D12DescriptorHeap* visibleHeap,
        std::vector<ComPtr<IUnknown>>& retained) const;
    void AppendDirectHeapBufferReferences(
        ID3D12DescriptorHeap* visibleHeap,
        std::vector<ComPtr<IUnknown>>& retained) const;

    // Before a bake draw, drain pending-raw and eligible deferred UMA texture slots
    // on visibleHeap (all shader-visible CBV_SRV_UAV heaps if nullptr). The deferred
    // creation budget is 2048 when maxCreates == 0, otherwise min(maxCreates, 2048).
    // QPC time is checked during the drain (250 ms default, 150 ms with an explicit limit).
    UINT FlushDeferredTexturesForBake(ID3D12DescriptorHeap* visibleHeap,
                                      UINT maxCreates = 0u) const noexcept;

    // Targeted GPU table variant for pending-raw, deferred, and evicted slots.
    // Visits at most 64 slots with up to 16 create attempts and a sampled 2 ms QPC budget.
    UINT FlushDeferredTextureRangeForBake(UINT64 gpuHandle, UINT count) const noexcept;

    bool ResolvePendingRawTokenForExternal(const CpuMirrorToken& tok,
                                           CpuMirrorToken& outRealToken,
                                           PendingRawMaterializeResult* outResult = nullptr,
                                           VerifiedMirrorRecord* outVerifiedRecord = nullptr) const noexcept;

    bool TryResolveGpuToStagingCpu(UINT64 handle, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& outStagingCpu) const noexcept;

    HRESULT CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                     D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                     UINT64 cbvTitleAddr = 0ull,
                                     UINT cbvTitleSize = 0u, CbvSnapshotPtr snapshot = {});

    HRESULT CreateShaderResourceView(ID3D12Resource* resource,
                                     const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                     D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                     bool skipReconcileForTrustedBuffer = false,
                                     bool allowNativeNv12PlaneSrv = false);

    HRESULT CreateUnorderedAccessView(ID3D12Resource* resource, ID3D12Resource* counter,
                                      const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                      const D3D12_RESOURCE_DESC* knownNativeDesc = nullptr);

    HRESULT RecordLazyShaderResourceView(ScarlettResource* sr,
                                         const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest);

    HRESULT RecordLazyUnorderedAccessView(ScarlettResource* sr, ID3D12Resource* counter,
                                          const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                          D3D12_CPU_DESCRIPTOR_HANDLE dest);

    HRESULT RecordLazyRenderTargetView(ScarlettResource* sr, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE dest);

    HRESULT RecordLazyDepthStencilView(ScarlettResource* sr, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE dest);

    HRESULT CreateRenderTargetView(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest);

    HRESULT CreateDepthStencilView(ID3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest);

    // Ensures a lazy RTV/DSV/UAV descriptor slot has materialized its underlying
    // ScarlettResource and written the real Desktop view into the staging/mirror slot.
    HRESULT MaterializeHandle(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T scarlettHandle,
                              D3D12_CPU_DESCRIPTOR_HANDLE* outNativeHandle = nullptr);

    template<class Record>
    HRESULT WithClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination, Record&& record,
                          const char** stage = nullptr)
    {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, destination, view, stage, false);
        if (FAILED(hr)) {
            return hr;
        }
        return record(view);
    }

    // Fast clear path used by RecordStartupClear: checks the slot's cached
    // kScarlettClearRestoreCommonGuid state before constructing ScarlettClearView,
    // eliminating per-clear COM GetPrivateData() calls and avoiding ComPtr copies on rejection.
    template<class Record>
    HRESULT WithClearViewRestoreCommon(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination, Record&& record,
                                       const char** stage = nullptr)
    {
        ScarlettClearView view{};
        const HRESULT hr = EnsureClearViewMaterialized(type, destination, view, stage, true);
        if (FAILED(hr)) {
            return hr;
        }
        return record(view);
    }

    // Non-owning snapshot of cached RTV/DSV clear metadata (zero ComPtr copies,
    // zero AddRef/Release, zero GetPrivateData() calls).
    struct CachedClearMetadata {
        ID3D12Resource* resource = nullptr;
        ID3D12DescriptorHeap* stagingHeap = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE nativeHandle{};
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        // New exit alongside format: the logical format recorded in
        // ClearMetadata::logicalFormat. Existing consumers may ignore it;
        // consumers that must decide surrogate-range handling (for example a
        // logical R9G9B9E5 clear) read this field instead of format.
        DXGI_FORMAT logicalFormat = DXGI_FORMAT_UNKNOWN;
        UINT mipSlice = 0u;
        UINT planeSlice = 0u;
        D3D12_DSV_FLAGS dsvFlags = D3D12_DSV_FLAG_NONE;
        bool clearRestoreCommon = false;
        bool lazyMaterialized = false;
    };

    bool TryGetCachedClearMetadata(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                                   CachedClearMetadata& out) const noexcept;

    // Releases any strong ClearMetadata::resource references pointing to nativeResource
    // across all RTV/DSV heaps so destroyed render targets and depth buffers are not pinned in VRAM.
    size_t PurgeClearViewResource(ID3D12Resource* nativeResource) noexcept;

    HRESULT CreateSampler(const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
    {
        if (!desc) {
            return E_INVALIDARG;
        }
        return Write<&ID3D12Device::CreateSampler>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, dest, {}, desc);
    }

    // Scarlett device slot 0x1E8. The title's extended sampler layout requires
    // an explicit decoder. Native samplers use CreateSampler directly.
    HRESULT WriteSamplerX(const void* samplerInfo, SIZE_T dest, DecodeSampler decode = nullptr,
                          void* context = nullptr);

    // Scarlett slot 0xC0 uses the same argument layout as the desktop simple
    // copy. Registered mirror sources can supply validated title descriptors.
    HRESULT CopyDescriptorsX(UINT count, SIZE_T dest, UINT64 source, UINT type, bool allowRawMirrorCopy = false);

    HRESULT CopyDescriptorsSimple(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                   D3D12_CPU_DESCRIPTOR_HANDLE source, D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        return CopySimple(count, dest.ptr, source.ptr, type, false, false);
    }

    HRESULT CopyDescriptorsSimpleWithRawFallback(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE source,
                                                  D3D12_DESCRIPTOR_HEAP_TYPE type, bool allowRawMirrorCopy)
    {
        return CopySimple(count, dest.ptr, source.ptr, type, false, allowRawMirrorCopy);
    }

    HRESULT CopyFromExternalRaw(UINT count, SIZE_T dest, UINT64 source, D3D12_DESCRIPTOR_HEAP_TYPE type);

    HRESULT CopyDescriptors(UINT destCount, const D3D12_CPU_DESCRIPTOR_HANDLE* destStarts, const UINT* destSizes,
                             UINT sourceCount, const D3D12_CPU_DESCRIPTOR_HANDLE* sourceStarts,
                             const UINT* sourceSizes, D3D12_DESCRIPTOR_HEAP_TYPE type);

    void Invalidate(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T start, UINT count);

private:
    HRESULT InitializeViewHeaps(Heap& heap, UINT increment);

    void CopyNullRawTwinToHandle(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dst) const noexcept
    {
        if (dst.ptr != 0u && heap.nullRawDescriptor_.ptr != 0u) {
            device_->CopyDescriptorsSimple(
                1u, dst, heap.nullRawDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }

    void CopyNullRawTwinRange(const Heap& heap, D3D12_CPU_DESCRIPTOR_HANDLE dstStart, UINT count) const noexcept;

    void WriteRawTwinCbvToHandles(const Heap& heap,
                                  const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis) const noexcept;

    void WriteRawTwinSrvToHandles(const Heap& heap,
                                  ID3D12Resource* resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
                                  ComPtr<ID3D12Resource>* outShadowRes = nullptr,
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept;

    void WriteRawTwinUavToHandles(const Heap& heap,
                                  ID3D12Resource* resource,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis,
                                  ComPtr<ID3D12Resource>* outShadowRes = nullptr,
                                  UavShadowEntry* outShadowEntry = nullptr) const noexcept;

    template<class Desc>
    void WriteRawTwinToHandles(const Heap& heap, ID3D12Resource* resource, const Desc* desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE staging,
                               D3D12_CPU_DESCRIPTOR_HANDLE visible,
                               ComPtr<ID3D12Resource>* outShadow,
                               UavShadowEntry* outEntry) const noexcept;

    struct Span {
        Heap* heap = nullptr;
        UINT index = 0;
        UINT count = 0;
    };

    // Batch copies and native lease snapshots share the same slot locks as
    // descriptor creation. Acquire every stripe once, in heap and stripe order.
    struct ViewRangeLocks {
        explicit ViewRangeLocks(const Span& span);
        ViewRangeLocks(const Span& first, const Span& second);
        ViewRangeLocks(const ViewRangeLocks&) = delete;
        ViewRangeLocks& operator=(const ViewRangeLocks&) = delete;

    private:
        struct StripeSet {
            ~StripeSet();
            void Lock(const Span& first, const Span& second);

            Heap* heap = nullptr;
            std::array<uint64_t, kNativeViewStripeCount / 64u> held{};
        };
        StripeSet first_;
        StripeSet second_;
    };

    static bool HasUnpublishedNativeSlots(const Span& span) noexcept;

    static D3D12_SAMPLER_DESC DefaultSampler() noexcept
    {
        D3D12_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1u;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        return sampler;
    }

    static bool GpuInitialized(const Heap& heap, UINT index, UINT count)
    {
        const UINT logical = heap.LogicalCount();
        if (index >= logical) {
            return heap.type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        }
        return Initialized(heap, index, (std::min)(count, logical - index));
    }

    static UINT ViewStride(const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) noexcept
    {
        if (!desc) return 0u;
        if (desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER)
            return EncodeBufferSrvStride(desc->Format, desc->Buffer.StructureByteStride,
                                         (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0u);
        // A typeless allocation can expose float and integer views, or
        // both a cube and an array. Classify the reconciled view itself.
        const DXGI_FORMAT format = desc->Format;
        if (IsStencilSrvViewFormat(format) || IsDepthStencilDxgiFormat(format) ||
            IsTypelessResourceFormat(format) ||
            (!GetUncompressedDxgiFormatBytes(format) && !IsBlockCompressedDxgiFormat(format)))
            return 0u;
        using Kind = srv_backing::IntegerFormatKind;
        const auto kind = srv_backing::ClassifyIntegerUmaSrvFormat(format);
        const UINT numeric = kind == Kind::Uint ? stride_layout::textureUint :
                             kind == Kind::Sint ? stride_layout::textureSint : 0u;
        switch (desc->ViewDimension) {
        case D3D12_SRV_DIMENSION_TEXTURE1D:      return stride_layout::texture1D | numeric;
        case D3D12_SRV_DIMENSION_TEXTURE2D:      return stride_layout::texture2D | numeric;
        case D3D12_SRV_DIMENSION_TEXTURE3D:      return stride_layout::texture3D | numeric;
        case D3D12_SRV_DIMENSION_TEXTURECUBE:    return stride_layout::textureCube | numeric;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: return stride_layout::texture2DArray | numeric;
        default: return 0u;
        }
    }

    // An unresolved or shadowed UAV never advertises a writable image.
    // Buffer stride metadata is also used before backing materialization.
    static UINT ViewStride(const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept
    {
        return desc ? EncodeBufferUavStride(*desc) : 0u;
    }

    UINT PublishedUavStride(ID3D12Resource* resource, ID3D12Resource* counter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, UINT preserved,
        const UavShadowEntry* shadow = nullptr) const noexcept
    {
        if (!desc || desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
            return stride_layout::IsBuffer(preserved) ? preserved : ViewStride(desc);
        if (!resource || counter || (shadow && (shadow->shadowResource || shadow->sourceNativeResource)))
            return 0u;
        const UINT tag = EncodeTextureUavStride(*desc);
        if (!tag || !device_) return 0u;
        const auto backing = resource->GetDesc();
        if (backing.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            backing.DepthOrArraySize != 1u || backing.SampleDesc.Count != 1u ||
            !(backing.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
            desc->Texture2D.MipSlice >= backing.MipLevels ||
            (backing.Format != desc->Format && backing.Format != GetDxgiTypelessFamily(desc->Format)) ||
            !view_reconcile_detail::SupportsTypedUavStore(*device_.Get(), desc->Format)) return 0u;
        return tag;
    }

    void CopyViewMetadata(const Span& dest, const Span& source) const;

    template<class Desc>
    HRESULT WriteTrackedViewImpl(const Span& span,
                                 ID3D12Resource* resource, ID3D12Resource* counter, const Desc* desc,
                                 UavShadowEntry shadow, UINT encodedStrideOverride,
                                 BufferViewProjection projection, const UmaBackingSpan& umaBacking = {});

    HRESULT WriteLooseSrv(D3D12_CPU_DESCRIPTOR_HANDLE dest, ID3D12Resource* resource,
                          const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                          UavShadowEntry shadow, UINT encodedStrideOverride,
                          UINT64 textureTitleAddr = 0ull) noexcept;

    void MaterializeRange(Heap& heap, UINT index, UINT count) const;

    UINT FlushDirtySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept;

    // Upgrades any lazy SRV/UAV slots in [index, index + count) whose underlying
    // ScarlettResource has already materialized (e.g. RT/DS/UAV rendered earlier).
    // Caller holds shared_lock(mutex_). Never forces VRAM allocation for unmaterialized
    // resources and never erases expired entries (preserving MaterializeHandle semantics).
    // Returns the number of lazy slots upgraded to native views.
    UINT UpgradeMaterializedLazySlotsInRange(Heap& heap, UINT index, UINT count) const noexcept;

    // Unified per-heap Descriptor Work Journal drains (P0-R4):
    // - DrainHeapDirectWorkLocked serves both recording (MaterializeDirtyForVisibleHeap)
    //   and submission (SyncTouchedMirroredHeapsForSubmission).
    // - DrainBackgroundTextureUpgradesLocked pumps the decoupled deferred texture upgrade
    //   queue without triggering raw mirror scans on untouched heaps.
    UINT DrainHeapDirectWorkLocked(
        Heap& heap,
        bool allowDeferredTexCreate,
        bool isSubmission,
        LONGLONG* outRebindTicks = nullptr,
        LONGLONG* outPendTicks = nullptr) const noexcept;

    UINT DrainBackgroundTextureUpgradesForHeapLocked(
        Heap& heap,
        bool allowCreate,
        LONGLONG* outDefDrainTicks = nullptr) const noexcept;

    UINT DrainBackgroundTextureUpgradesLocked(
        bool allowCreate,
        LONGLONG* outDefDrainTicks = nullptr) const noexcept;

    static bool ValidType(D3D12_DESCRIPTOR_HEAP_TYPE type)
    {
        return static_cast<UINT>(type) < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES;
    }

    static bool HasAlias(const Alias& alias) { return alias.base || alias.increment; }

    HRESULT ResolveGpuTableForTranslatedOnce(UINT64 titleHandle, UINT tableCount,
                                             D3D12_GPU_DESCRIPTOR_HANDLE& outGpu,
                                             ID3D12DescriptorHeap** outVisibleHeap,
                                             UINT* outHeapIndex,
                                             D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
                                             ComPtr<DynamicTableLease>* outLease,
                                             bool requireFullSpan,
                                             bool requireCbvSnapshot,
                                             std::span<const uint32_t> halfViewRelSlots,
                                             bool allowFallbackShrink,
                                             bool allowFailLog,
                                             UINT* outFailedLeaseReq,
                                             std::shared_ptr<DynamicTablePool>* outFailedPool,
                                             UINT* outResolvedCount, UINT minimumSpan,
                                             uint8_t rawUavDwordMask,
                                             std::span<const CpuMirrorToken> preScannedTokens = {},
                                             bool reuseOnly = false,
                                             const TableMutationStamp* initialSnapshotStamp = nullptr) const noexcept;

    ComPtr<DynamicTableLease> LeaseDynamicViews(const Heap& heap, UINT count,
                                                bool fromHighEnd = false,
                                                DynamicTablePool::AllocationFailure* failure = nullptr,
                                                bool allowWideZoneSpill = true) const noexcept;

    HRESULT CreateVisibleHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc, const HeapOptions& options, Heap& heap);

    static bool IsPlacedGpuAliasSrvCandidate(const ScarlettResource& resource) noexcept;

    bool ResolvePlacedGpuAliasTargetForSrv(
        ScarlettResource* sr,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        ComPtr<ScarlettResource>& outProxy,
        ComPtr<ID3D12Resource>& outNative,
        bool* outHasCoLocatedTexture = nullptr,
        DXGI_FORMAT* outCrossFormatTwinFormat = nullptr,
        UINT* outPackedAliasBackingMips = nullptr) const noexcept;

    static const D3D12_SHADER_RESOURCE_VIEW_DESC* PreservePlacedAliasSrvDesc(
        const D3D12_RESOURCE_DESC& origScarlettDesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
        D3D12_SHADER_RESOURCE_VIEW_DESC& scratchOut, UINT packedAliasBackingMips) noexcept;

    void Unregister(Heap* heap);

    Span FindCpu(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T handle, UINT count) const;

    bool FindRanges(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* starts,
                    const UINT* sizes, std::vector<Span>& spans, UINT64& total) const;

    static bool Overlaps(const Span& a, const Span& b)
    {
        return a.heap == b.heap && a.index < b.index + b.count && b.index < a.index + a.count;
    }

    static bool Initialized(const Heap& heap, UINT index, UINT count) noexcept
    {
        if (!heap.initialized_ || index > heap.initializedCount_ || count > heap.initializedCount_ - index) {
            return false;
        }
        for (UINT i = 0; i < count; ++i) {
            if (heap.initialized_[index + i].load(std::memory_order_acquire) == Heap::kSlotStateUninitialized) {
                return false;
            }
        }
        return true;
    }

    static bool Accessible(UINT64 address, UINT64 bytes, bool writable);

    static bool CanMirror(const Span& span, bool requirePreProbe = false) noexcept;

    void ClearNativeViewSlot(Heap& heap, UINT index) const;

    void ClearInitialized(const Span& span) const;

    static void PopulateRtvClearSlice(ClearMetadata& metadata, const D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept;

    static void PopulateDsvClearSlice(ClearMetadata& metadata, const D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept;

    static uint8_t ProbeClearRestoreCommon(ID3D12Resource* resource) noexcept;

    static ClearMetadata BuildRtvClearMetadata(ID3D12Resource* resource,
                                               const D3D12_RENDER_TARGET_VIEW_DESC* desc) noexcept;

    static ClearMetadata BuildDsvClearMetadata(ID3D12Resource* resource,
                                               const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) noexcept;

    D3D12_RENDER_TARGET_VIEW_DESC MakeNullRtvDesc(const D3D12_RENDER_TARGET_VIEW_DESC* reconciled) const noexcept;

    D3D12_DEPTH_STENCIL_VIEW_DESC MakeNullDsvDesc(const D3D12_DEPTH_STENCIL_VIEW_DESC* reconciled) const noexcept;

    D3D12_UNORDERED_ACCESS_VIEW_DESC MakeNullUavDesc(
        const D3D12_RESOURCE_DESC& plannedDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled) const noexcept;

    D3D12_SHADER_RESOURCE_VIEW_DESC MakeNullSrvDesc(
        const D3D12_RESOURCE_DESC& plannedDesc,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* reconciled) const noexcept;

    HRESULT EnsureClearViewMaterialized(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T destination,
                                        ScarlettClearView& outView, const char** stage,
                                        bool requireRestoreCommon = false);

    static bool Is8BitStencilOrUavFormat(DXGI_FORMAT format) noexcept;

    static bool IsExplicitDepthStencilFormat(DXGI_FORMAT format) noexcept;

    static bool HasStencilPlaneFormat(DXGI_FORMAT format) noexcept;

    static bool AreCopyCompatibleTextureFormats(DXGI_FORMAT a, DXGI_FORMAT b) noexcept;

    static UavShadowEntry BuildUavShadowEntry(
        ComPtr<ID3D12Resource> shadowResource,
        ID3D12Resource* sourceNativeResource,
        const D3D12_RESOURCE_DESC& srcDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* origUavDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* shadowUavDesc) noexcept;

    ComPtr<ID3D12Resource> CreateStencilCopyStagingBuffer(UINT64 minBytes) const noexcept;

    struct ThreadEvictionEpochBatch {
        using FlushFn = void (*)(ScarlettDescriptorBridge* bridge,
                                 bool bumpRecordEvict,
                                 bool bumpDirectMirror,
                                 bool bumpPendingRaw) noexcept;
        uint32_t depth = 0u;
        ScarlettDescriptorBridge* bridge = nullptr;
        FlushFn flushFn = nullptr;
        bool deferredTexEvictBumped = false;
        bool dirtyRecordEvict = false;
        bool dirtyDirectMirror = false;
        bool dirtyPendingRaw = false;

        void Flush() noexcept
        {
            if (bridge && flushFn && (dirtyRecordEvict || dirtyDirectMirror || dirtyPendingRaw)) {
                flushFn(bridge, dirtyRecordEvict, dirtyDirectMirror, dirtyPendingRaw);
            }
            bridge = nullptr;
            flushFn = nullptr;
            deferredTexEvictBumped = false;
            dirtyRecordEvict = false;
            dirtyDirectMirror = false;
            dirtyPendingRaw = false;
        }
    };

    static ThreadEvictionEpochBatch& CurrentThreadEvictionEpochBatch() noexcept
    {
        static thread_local ThreadEvictionEpochBatch s_batch{};
        return s_batch;
    }

    static void FlushBatchedEvictionEpochs(
        ScarlettDescriptorBridge* self,
        bool bumpRecordEvict,
        bool bumpDirectMirror,
        bool bumpPendingRaw) noexcept;

    bool RecordUavShadowSyncImpl(
        ID3D12GraphicsCommandList* list,
        const UavShadowEntry& entry,
        bool isPreSync,
        D3D12_RESOURCE_STATES sourceCurrentState,
        D3D12_RESOURCE_STATES shadowCurrentState,
        std::vector<ComPtr<ID3D12Resource>>* outKeepAlive,
        bool* outClobberedGraphicsAndHeaps = nullptr,
        std::span<const D3D12_RESOURCE_STATES> sourceSubresourceStates = {},
        bool avoidDepthDraw = false,
        bool* pipelineStatisticsConflict = nullptr,
        std::span<const WritableBufferRange> clearBufferRanges = {}) const noexcept;

    void TrackDeferredVaSlot(UINT64 titleVa, uint64_t heapId, UINT slot, uint64_t pendingSeq,
                             uint64_t tokenSig = 0ull) const noexcept;

    DXGI_FORMAT MapShadowUavViewFormat(DXGI_FORMAT viewFormat,
                                       UINT planeSlice = 0u,
                                       DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN) const noexcept
    {
        return pc_compat::MapShadowUavViewFormat(device_.Get(), viewFormat, planeSlice, sourceFormat);
    }

    DXGI_FORMAT MapShadowUavResourceFormat(DXGI_FORMAT format,
                                           DXGI_FORMAT requestedViewFormat = DXGI_FORMAT_UNKNOWN,
                                           UINT planeSlice = 0u) const noexcept
    {
        return pc_compat::MapShadowUavResourceFormat(*device_.Get(), format, requestedViewFormat, planeSlice);
    }

    static const D3D12_UNORDERED_ACCESS_VIEW_DESC* ClampUavDescToResource(
        const D3D12_RESOURCE_DESC& resDesc,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* inDesc,
        D3D12_UNORDERED_ACCESS_VIEW_DESC& outDesc) noexcept;

    static bool NeedsUavShadow(const D3D12_RESOURCE_DESC& resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
        const ScarlettViewReconcileResult& diagnostics) noexcept;
    bool PrepareUavShadow(ID3D12Resource* sourceNative,
        const D3D12_RESOURCE_DESC& resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* original,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* reconciled, ID3D12Resource*& counter,
        ComPtr<ID3D12Resource>& shadow, D3D12_UNORDERED_ACCESS_VIEW_DESC& storage,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC*& desc, UINT& stride,
        bool halfView, bool& reinterpretedHalf) const noexcept;

    void InitializeEmptyDesktopSlot(Heap& heap, UINT index) const;

    bool WriteFallbackSlot(Heap& destHeap, UINT destIndex, UINT64 rawSourceAddr, UINT rawStride) const;

    HRESULT PrepareCopySource(const Span& source, bool allowRawMirrorCopy) const;

    HRESULT CopySimple(UINT count, SIZE_T dest, SIZE_T source, D3D12_DESCRIPTOR_HEAP_TYPE type,
                       bool privateCopy, bool allowRawMirrorCopy);

    bool Publish(const Span& span,
                 const CpuMirrorToken* mirrorTokenOverride = nullptr,
                 bool zeroMirrorAlias = false,
                 const void* rawMirrorSource = nullptr,
                 bool rawMirrorSourceValidated = false) const;

    static void CopyHeapMetadata(const Span& dest, const Span& source);

    bool Copy(const Span& dest, const Span& source);

    template<auto Method, class Desc>
    HRESULT WriteClearView(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                           ClearMetadata metadata, ID3D12Resource* resource, const Desc* desc);

    HRESULT WriteUavWithShadow(D3D12_CPU_DESCRIPTOR_HANDLE dest, UavShadowEntry shadowEntry,
                               ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                               UINT encodedStrideOverride = 0u);

    // Caller holds the slot's view stripe and heap mutex until publication finishes.
    HRESULT PublishShadowUavSlotLocked(const Span& span, UavShadowEntry shadow,
        ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, UINT encodedStride,
        bool retryLazy, std::shared_ptr<const NativeView>& displacedView) const noexcept;

    bool IsLooseWritableMirrorDestLocked(SIZE_T destination) const noexcept
    {
        if (destination < 0x10000u || !cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) {
            return false;
        }
        const UINT64 addr = static_cast<UINT64>(destination);
        for (const Heap* heap : heaps_) {
            if (!heap) continue;
            for (const Range& r : heap->cpuRanges_) {
                if (!r.Valid()) continue;
                const UINT64 spanBytes = UINT64{r.count} * r.increment;
                if (addr >= r.base && (addr - r.base) < spanBytes) {
                    return false;
                }
            }
        }
        return true;
    }

    UINT RefreshDirectTitleCbvsLocked(Heap& heap) const noexcept;

    template<auto Method, class... Args>
    HRESULT Write(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                  BufferViewProjection projection, Args... args)
    {
        BridgeSharedLockGuard lock(*this);
        const Span span = FindCpu(type, dest.ptr, 1);
        if (!span.heap) {
            if (!IsLooseWritableMirrorDestLocked(dest.ptr)) {
                return E_INVALIDARG;
            }
            if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateShaderResourceView)> &&
                          sizeof...(Args) == 2u) {
                auto writeLooseSrv = [&](ID3D12Resource* resource,
                                         const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) noexcept -> HRESULT {
                    return WriteLooseSrv(dest, resource, desc, {}, 0u, projection.titleVa);
                };
                return writeLooseSrv(args...);
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateUnorderedAccessView)> &&
                                 sizeof...(Args) == 3u) {
                auto writeLooseUav = [&](ID3D12Resource* resource, ID3D12Resource* counter,
                                         const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept -> HRESULT {
                    const UINT encodedStride = ViewStride(desc);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC rawConvertedDesc{};
                    UavShadowEntry unalignedShadow{};
                    if (!counter && !PrepareRawBufferView(resource, desc, rawConvertedDesc, unalignedShadow)) {
                        return E_OUTOFMEMORY;
                    }
                    if (!resource && !desc) {
                        if (!descriptor_bridge_detail::SehZeroMemory(
                                reinterpret_cast<void*>(dest.ptr), sizeof(CpuMirrorToken))) {
                            return E_INVALIDARG;
                        }
                    } else {
                        CpuMirrorToken mirrorTok{};
                        const UavShadowEntry* shadowPtr =
                            unalignedShadow.shadowResource ? &unalignedShadow : nullptr;
                        if (!InternUavMirrorToken(resource, counter, desc, encodedStride, mirrorTok, shadowPtr,
                                                  false, 0ull, 0ull, 0ull, true, projection.titleVa)) {
                            return E_OUTOFMEMORY;
                        }
                        if (!descriptor_bridge_detail::SehCopyMemory(
                                reinterpret_cast<void*>(dest.ptr), &mirrorTok, sizeof(mirrorTok))) {
                            return E_INVALIDARG;
                        }
                    }
                    if (PhaseProfileRuntimeEnabled()) {
                        cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    return S_OK;
                };
                return writeLooseUav(args...);
            } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateSampler)> &&
                                 sizeof...(Args) == 1u) {
                auto writeLooseSampler = [&](const D3D12_SAMPLER_DESC* samplerDesc) noexcept -> HRESULT {
                    if (!samplerDesc) {
                        return E_INVALIDARG;
                    }
                    SamplerMirrorToken tok{};
                    if (!samplerMirrorStore_.Intern(*samplerDesc, tok)) {
                        return E_OUTOFMEMORY;
                    }
                    if (!descriptor_bridge_detail::SehCopyMemory(
                            reinterpret_cast<void*>(dest.ptr), &tok, sizeof(tok))) {
                        return E_INVALIDARG;
                    }
                    if (PhaseProfileRuntimeEnabled()) {
                        cpuMirrorStats_.xrayLooseMirrorWrites.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    return S_OK;
                };
                return writeLooseSampler(args...);
            } else {
                return E_INVALIDARG;
            }
        }
        if (!CanMirror(span)) {
            return E_ACCESSDENIED;
        }
        if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateShaderResourceView)> &&
                      sizeof...(Args) == 2u) {
            auto writeSrv = [&](ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
                return WriteTrackedViewImpl(span, resource, nullptr, desc, {}, 0u, projection);
            };
            return writeSrv(args...);
        } else if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateUnorderedAccessView)> &&
                             sizeof...(Args) == 3u) {
            auto writeUav = [&](ID3D12Resource* resource, ID3D12Resource* counter,
                                const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) {
                return WriteTrackedViewImpl(span, resource, counter, desc, {}, 0u, projection);
            };
            return writeUav(args...);
        }
        std::unique_lock<std::recursive_mutex> viewLock;
        if (span.heap->viewStripes_) {
            viewLock = std::unique_lock(span.heap->ViewStripe(span.index).mutex);
            if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
                ClearPendingRawSlot(*span.heap, span.index);
            }
            span.heap->ClearSlotViewMetadata(span.index);
            (void)ResetNativeViewLocked(*span.heap, span.index);
            span.heap->SetEncodedStride(span.index, 0u);
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE nativeSlot = span.heap->CpuAt(span.index);
        if constexpr (std::is_same_v<decltype(Method), decltype(&ID3D12Device::CreateSampler)> &&
                      sizeof...(Args) == 1u) {
            if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
                span.heap->mirrorXboxCpu_ &&
                span.heap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
                auto getSamplerDesc = [](const D3D12_SAMPLER_DESC* s) noexcept { return s; };
                const D3D12_SAMPLER_DESC* samplerDesc = getSamplerDesc(args...);
                SamplerMirrorToken tok{};
                if (samplerDesc && samplerMirrorStore_.Intern(*samplerDesc, tok)) {
                    const auto& alias = span.heap->cpuRanges_[0];
                    void* aliasDst = reinterpret_cast<void*>(static_cast<SIZE_T>(alias.At(span.index)));
                    std::lock_guard<std::mutex> syncLock(samplerSyncMutex_);
                    (device_.Get()->*Method)(args..., nativeSlot);
                    bool writeOk = descriptor_bridge_detail::SehCopyMemory(aliasDst, &tok, sizeof(tok));
                    if (writeOk && alias.increment > sizeof(tok)) {
                        writeOk = descriptor_bridge_detail::SehZeroMemory(
                            static_cast<uint8_t*>(aliasDst) + sizeof(tok),
                            alias.increment - sizeof(tok));
                    }
                    if (!writeOk) {
                        return E_ACCESSDENIED;
                    }
                    if (span.index < span.heap->DirectVisibleCount()) {
                        const auto destVis = static_cast<SIZE_T>(span.heap->cpuRanges_[2].At(span.index));
                        device_->CopyDescriptorsSimple(1u, {destVis}, nativeSlot, span.heap->type_);
                    }
                    (void)span.heap->EnsureLastSyncedTokenSigs();
                    span.heap->StoreLastSyncedTokenSig(span.index, ComputeSamplerMirrorTokenSig(tok));
                    span.heap->samplerMirrorHash0_.store(0ull, std::memory_order_release);
                    span.heap->initialized_[span.index].store(Heap::kSlotStateNative, std::memory_order_release);
                    return S_OK;
                }
            }
        }
        (device_.Get()->*Method)(args..., nativeSlot);
        if (!Publish(span)) {
            return E_ACCESSDENIED;
        }
        return S_OK;
    }

    struct CpuMirrorStatCounters {
        std::atomic<UINT64> tableSyncs{0ull};
        std::atomic<UINT64> cbvMirrored{0ull};
        std::atomic<UINT64> srvMirrored{0ull};
        std::atomic<UINT64> uavMirrored{0ull};
        std::atomic<UINT64> lazyMirrored{0ull};
        std::atomic<UINT64> nullSlots{0ull};
        std::atomic<UINT64> bindlessPages{0ull};
        std::atomic<UINT64> bindlessSlots{0ull};
        std::atomic<UINT64> writeWatchActive{0ull};
        std::atomic<UINT64> resolveOom{0ull};
        std::atomic<UINT64> resolveInv{0ull};
        std::atomic<UINT64> resolveDirectInPlace{0ull};
        std::atomic<UINT64> resolveDynLease{0ull};
        std::atomic<UINT64> srvTableReuseCandidates{0ull};
        std::atomic<UINT64> srvTableReuseHits{0ull};
        std::atomic<UINT64> pendingSrvTableCandidates{0ull};
        std::atomic<UINT64> pendingSrvTableReuseHits{0ull};
        std::atomic<UINT64> tableMutGenReuseHits{0ull};
        std::atomic<UINT64> shardInvReuseHits{0ull};
        std::atomic<UINT64> fastNotBufferSkips{0ull};
        std::atomic<UINT64> touchedHeapSyncSkips{0ull};
        std::atomic<UINT64> bgTexUpgradeDrains{0ull};
        std::atomic<UINT64> drawTableSizeAnomalies{0ull};
        std::atomic<UINT64> drawTableMismatchRebuilds{0ull};
        std::atomic<UINT64> fastReuseAttempts{0ull};
        std::atomic<UINT64> fastReuseCbvHits{0ull};
        std::atomic<UINT64> fastReuseTokenCmpHits{0ull};
        std::atomic<UINT64> fastReuseProbeAttempts{0ull};
        std::atomic<UINT64> fastReuseProbeRoHits{0ull};
        std::atomic<UINT64> fastReuseTokenCmpNoBufferRejects{0ull};
        std::atomic<UINT64> fastReuseMissNoSrcWay{0ull};
        std::atomic<UINT64> fastReuseMissNotEligible{0ull};
        std::atomic<UINT64> fastReuseMissHasTitleCbv{0ull};
        std::atomic<UINT64> fastReuseMissCbvChanged{0ull};
        std::atomic<UINT64> fastReuseMissMutGen{0ull};
        std::atomic<UINT64> fastReuseMissTokenMismatch{0ull};
        std::atomic<UINT64> fastReuseMissRoUnarmed{0ull};
        std::atomic<UINT64> fastReuseMissRoGeom{0ull};
        std::atomic<UINT64> fastReuseMissRoBlockVer{0ull};
        std::atomic<UINT64> fastReuseMissRoXmem{0ull};
        std::atomic<UINT64> fastReuseMissRoPageFault{0ull};
        std::atomic<UINT64> fastReuseMissEpoch{0ull};
        std::atomic<UINT64> fastReuseMissRangeOrFlags{0ull};
        std::atomic<UINT64> fastReuseMissLeaseRetired{0ull};
        std::atomic<UINT64> fastReusePublishRoUnarmed{0ull};
        std::atomic<UINT64> fastReusePublishHasTitleCbv{0ull};
        std::atomic<UINT64> fastReuseBackfillUpgrades{0ull};
        std::atomic<UINT64> fastReuseSelfTicks{0ull};
        std::atomic<UINT64> bindingPlanHits{0ull};
        std::atomic<UINT64> bindingPlanCbvPatchHits{0ull};
        std::atomic<UINT64> bindingPlanMisses{0ull};
        std::atomic<UINT64> bindingPlanPublishes{0ull};
        std::atomic<UINT64> accessSummaryBuilt{0ull};
        std::atomic<UINT64> accessSummaryReused{0ull};
        std::atomic<UINT64> uavShadowRetainFailures{0ull};
        std::atomic<UINT64> profUdSetupTicks{0ull};
        std::atomic<UINT64> profUdSyncTicks{0ull};
        std::atomic<UINT64> profUdSyncDirTicks{0ull};
        std::atomic<UINT64> profUdSyncCbvTicks{0ull};
        std::atomic<UINT64> profUdSyncMatTicks{0ull};
        std::atomic<UINT64> profUdSyncPendTicks{0ull};
        std::atomic<UINT64> profUdSyncDefTexTicks{0ull};
        std::atomic<UINT64> profUdCopyTicks{0ull};
        std::atomic<UINT64> profUdPopOtherTicks{0ull};
        std::atomic<UINT64> profUdCopyRuns{0ull};
        std::atomic<UINT64> profUdStripeLocks{0ull};
        std::atomic<UINT64> profUdSyncCalls{0ull};
        std::atomic<UINT64> profUdSyncDirCalls{0ull};
        std::atomic<UINT64> profUdSyncCbvCalls{0ull};
        std::atomic<UINT64> profUdSyncMatCalls{0ull};
        // Zero-overhead-when-off X-ray breakdown (only sampled when the phase profile is enabled).
        std::atomic<UINT64> xrayPopHitLockTicks{0ull};
        std::atomic<UINT64> xrayPopHitPostTicks{0ull};
        std::atomic<UINT64> xrayPopHitPostMarkTicks{0ull};
        std::atomic<UINT64> xrayPopHitPostShdTicks{0ull};
        std::atomic<UINT64> xrayPopFillTicks{0ull};
        std::atomic<UINT64> xrayPopDispTicks{0ull};
        std::atomic<UINT64> xrayMatSrvTicks{0ull};
        std::atomic<UINT64> xrayMatUavTicks{0ull};
        std::atomic<UINT64> xrayMatLazyTicks{0ull};
        std::atomic<UINT64> xrayMatLazySrvTicks{0ull};
        std::atomic<UINT64> xrayMatLazyAliasTicks{0ull};
        std::atomic<UINT64> xrayMatLazyEnsureTicks{0ull};
        std::atomic<UINT64> xrayMatLazyEnsureCnt{0ull};
        std::atomic<UINT64> xrayMatLazyUavTicks{0ull};
        std::atomic<UINT64> xrayMatLazyUavMarkTicks{0ull};
        std::atomic<UINT64> xrayMatLazySrvCnt{0ull};
        std::atomic<UINT64> xrayMatLazyRedirCnt{0ull};
        std::atomic<UINT64> xrayMatLazyUavCnt{0ull};
        std::atomic<UINT64> xrayMatRawTwinTicks{0ull};
        std::atomic<UINT64> xrayPendHistTicks{0ull};
        std::atomic<UINT64> xrayPendDecTicks{0ull};
        std::atomic<UINT64> xrayPendDecCnt{0ull};
        std::atomic<UINT64> xrayPendDecNullCnt{0ull};
        std::atomic<UINT64> xrayPendFlockHits{0ull};
        std::atomic<UINT64> xrayPendInternTicks{0ull};
        std::atomic<UINT64> xrayPendTrackTicks{0ull};
        std::atomic<UINT64> xrayVaInvGlobalCnt{0ull};
        std::atomic<UINT64> xrayVaInvShardCnt{0ull};
        std::atomic<UINT64> xrayLooseMirrorWrites{0ull};
        std::atomic<UINT64> xrayDirectCbvRefreshes{0ull};
        std::atomic<UINT64> xrayOvHits{0ull};
        std::atomic<UINT64> xrayOvMisses{0ull};
        std::atomic<UINT64> xrayOvPurgeCalls{0ull};
        std::atomic<UINT64> xrayOvPurgeHits{0ull};
        std::atomic<UINT64> xrayOvPurgeAborts{0ull};
        // R140 stage 1 observability: overflow bufAccess copy and Entry move/reset counts.
        std::atomic<UINT64> xrayOvHitBufAccessCopies{0ull};
        std::atomic<UINT64> xrayOvHitBufAccessCopyTicks{0ull};
        std::atomic<UINT64> xrayOvFillBufAccessCopies{0ull};
        std::atomic<UINT64> xrayOvFillBufAccessCopyTicks{0ull};
        std::atomic<UINT64> xrayOvEntryMoves{0ull};
        std::atomic<UINT64> xrayOvEntryResets{0ull};
        std::atomic<UINT64> xrayMirrorPagesScanned{0ull};
        std::atomic<UINT64> xrayMirrorPagesHashSkipped{0ull};
        std::atomic<UINT64> xrayMirrorCbvTicks{0ull};
        std::atomic<UINT64> xrayMirrorCbvCandidates{0ull};
        std::atomic<UINT64> xrayMirrorCbvRefreshed{0ull};
        std::atomic<UINT64> xrayMirrorCbvAliasHits{0ull};
        std::atomic<UINT64> xrayMirrorCbvRoSkips{0ull};
        std::atomic<UINT64> xrayMirrorCbvRebuilds{0ull};
        std::atomic<UINT64> xrayMirrorRebindTicks{0ull};
        std::atomic<UINT64> xrayMirrorPendTicks{0ull};
        std::atomic<UINT64> xrayMirrorDefDrainTicks{0ull};
        std::atomic<UINT64> xrayMirrorScanTicks{0ull};
        std::atomic<UINT64> xrayMirrorScanFast{0ull};
        std::atomic<UINT64> xrayMirrorScanFull{0ull};
        std::atomic<UINT64> xrayMirrorScanFaultDisarms{0ull};
        std::atomic<UINT64> xrayMirrorScanForceDirtyBlocks{0ull};
        std::atomic<UINT64> xrayMirrorSampTicks{0ull};
        std::atomic<UINT64> xrayMirrorRoBlocksSkipped{0ull};
        std::atomic<UINT64> xrayMirrorRoBlocksVisited{0ull};
        std::atomic<UINT64> xrayMaxDirectSlot{0ull};
        std::atomic<UINT64> xrayMinOverflowSlot{UINT64_MAX};
        std::atomic<UINT64> xrayMaxOverflowSlot{0ull};
        std::atomic<UINT64> xrayDirectStageCount{0ull};
        std::atomic<UINT64> xrayOverflowStageCount{0ull};

        void RecordStagedSlot(UINT slot, UINT directLimit) noexcept
        {
            const UINT64 idx = static_cast<UINT64>(slot);
            if (slot < directLimit) {
                xrayDirectStageCount.fetch_add(1ull, std::memory_order_relaxed);
                UINT64 cur = xrayMaxDirectSlot.load(std::memory_order_relaxed);
                while (idx > cur && !xrayMaxDirectSlot.compare_exchange_weak(
                           cur, idx, std::memory_order_relaxed)) {}
            } else {
                xrayOverflowStageCount.fetch_add(1ull, std::memory_order_relaxed);
                UINT64 curMin = xrayMinOverflowSlot.load(std::memory_order_relaxed);
                while (idx < curMin && !xrayMinOverflowSlot.compare_exchange_weak(
                           curMin, idx, std::memory_order_relaxed)) {}
                UINT64 curMax = xrayMaxOverflowSlot.load(std::memory_order_relaxed);
                while (idx > curMax && !xrayMaxOverflowSlot.compare_exchange_weak(
                           curMax, idx, std::memory_order_relaxed)) {}
            }
        }
    };

    static bool PhaseProfileRuntimeEnabled() noexcept
    {
        return PhaseProfileEnabled();
    }

    struct MirrorViewRecord {
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> counter;
        std::shared_ptr<ScarlettResourceLazyHandle> lazyHandle;
        std::shared_ptr<ScarlettResourceLazyHandle> counterLazyHandle;
        std::shared_ptr<const DeferredUmaTexMirrorDesc> deferredUmaTex;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        UavShadowEntry uavShadow{};
        BufferViewProjection projection{};
        UmaBackingSpan umaBacking{};
        uint64_t contentHash = 0ull;
        uint32_t generation = 0u;
        uint32_t encodedStride = 0u;
        uint8_t kind = kCpuMirrorKindNone;
        bool useDefaultDesc = false;
        // Lock-free once-computed reconciliation cache for kCpuMirrorKindLazySrv.
        // Never stores a strong ComPtr so VRAM lifetime remains strictly governed by lazyHandle.
        // resolvedLazySrvTopologyEpoch holds vaTopologyEpoch_ when no placed GPU alias existed,
        // or UINT64_MAX when the resource is permanently ineligible for placed GPU alias redirect.
        mutable std::atomic<uint8_t> resolvedLazySrvState{0u};
        mutable std::atomic<uint64_t> resolvedLazySrvTopologyEpoch{0ull};
        mutable ID3D12Resource* resolvedLazySrvExpectedNative = nullptr;
        mutable D3D12_SHADER_RESOURCE_VIEW_DESC resolvedLazySrvDesc{};
        mutable bool resolvedLazySrvUseDefault = false;
        mutable bool resolvedLazySrvNeedsUnalignedShadow = false;
        mutable uint32_t resolvedLazySrvEncodedStride = 0u;
        // Lock-free once-computed reconciliation cache for redirected placed GPU alias LazySrv
        // (keyed by target native pointer + target format; never holds ComPtr).
        // Lock-free once-computed reconciliation cache for non-shadow kCpuMirrorKindLazyUav.
        mutable std::atomic<uint8_t> resolvedLazyUavState{0u};
        mutable ID3D12Resource* resolvedLazyUavExpectedNative = nullptr;
        mutable ID3D12Resource* resolvedLazyUavExpectedCounter = nullptr;
        mutable D3D12_UNORDERED_ACCESS_VIEW_DESC resolvedLazyUavDesc{};
        mutable bool resolvedLazyUavUseDefault = false;
        mutable uint32_t resolvedLazyUavEncodedStride = 0u;
        // Lock-free once-computed view title VA cache (0 = uncached, UINT64_MAX = verified 0).
        mutable std::atomic<uint64_t> cachedTitleVa{0ull};
        // Non-zero when a PendingRaw buffer SRV fell back to an unregistered UMA upload/slab
        // resource at this title VA, so mirrored slots rebind if a live GPU buffer materializes.
        mutable std::atomic<uint64_t> umaFallbackBufTitleVa{0ull};
        // Set when any PendingRaw decode produces or deduplicates onto this record.
        mutable std::atomic<bool> referencedByPendingRaw{false};
    };

    static BufferProjectionRange GetBufferProjectionRange(const MirrorViewRecord& record) noexcept;

    struct DeferredUmaTexKeyPayload {
        uint64_t scarlettAlignment;
        uint64_t scarlettWidth;
        uint32_t createFmt;
        uint32_t viewFmt;
        uint32_t expectedDim;
        uint32_t viewDim;
        uint32_t width;
        uint32_t height;
        uint32_t mostDetailedMip;
        uint32_t srvMipLevels;
        uint32_t minResidentMip;
        uint32_t minLodClampBits;
        uint32_t shader4ComponentMapping;
        uint32_t scarlettDim;
        uint32_t scarlettHeight;
        uint32_t scarlettFormat;
        uint32_t scarlettSampleCount;
        uint32_t scarlettSampleQuality;
        uint32_t scarlettLayout;
        uint32_t scarlettFlags;
        uint16_t depthOrArray;
        uint16_t mipLevels;
        uint16_t scarlettDepthOrArray;
        uint16_t scarlettMipLevels;
    };
    static_assert(sizeof(DeferredUmaTexKeyPayload) == 96u);
    static_assert(std::is_trivially_copyable_v<DeferredUmaTexKeyPayload>);

    struct MirrorViewKey {
        uint8_t kind = kCpuMirrorKindNone;
        bool useDefaultDesc = false;
        uint64_t primaryPtr = 0ull;
        uint64_t counterPtr = 0ull;
        std::array<uint8_t, 96u> descBytes{};
        uint32_t descLen = 0u;
        uint32_t eagerEncodedStride = 0u;
        BufferViewProjection projection{};
        uint64_t shadowSrcOffset = 0ull;
        uint64_t shadowCopyBytes = 0ull;
        std::pair<UINT64, UINT64> umaBackingRange{};
        const std::atomic<bool>* sparsePiece = nullptr;

        bool operator==(const MirrorViewKey& other) const noexcept
        {
            return kind == other.kind &&
                   useDefaultDesc == other.useDefaultDesc &&
                   primaryPtr == other.primaryPtr &&
                   counterPtr == other.counterPtr &&
                   eagerEncodedStride == other.eagerEncodedStride &&
                   projection == other.projection &&
                   shadowSrcOffset == other.shadowSrcOffset &&
                   shadowCopyBytes == other.shadowCopyBytes &&
                   umaBackingRange == other.umaBackingRange &&
                   sparsePiece == other.sparsePiece &&
                   descLen == other.descLen &&
                   (descLen == 0u || std::memcmp(descBytes.data(), other.descBytes.data(), descLen) == 0);
        }
    };

    static uint64_t HashMirrorViewKey(const MirrorViewKey& key) noexcept;

    struct MirrorViewKeyHash {
        size_t operator()(const MirrorViewKey& key) const noexcept
        {
            return static_cast<size_t>(HashMirrorViewKey(key));
        }
    };

    static uint32_t PackKindAndGen(uint8_t kind, uint32_t gen) noexcept
    {
        return (static_cast<uint32_t>(kind) & 0xFu) | ((gen & 0x0FFFFFFFu) << 4u);
    }

    static uint8_t UnpackKind(uint32_t kindAndGen) noexcept
    {
        return static_cast<uint8_t>(kindAndGen & 0xFu);
    }

    static uint32_t UnpackGen(uint32_t kindAndGen) noexcept
    {
        return kindAndGen >> 4u;
    }

    static uint64_t ComputeCpuMirrorTokenSig(const CpuMirrorToken& tok) noexcept
    {
        uint64_t w[4]{};
        std::memcpy(w, &tok, sizeof(w));
        uint64_t h = SplitMix64(w[0]);
        h = SplitMix64(h ^ w[1]);
        h = SplitMix64(h ^ w[2]);
        h = SplitMix64(h ^ w[3]);
        return (h == 0ull) ? 1ull : h;
    }

    static constexpr uint64_t ComputeFailedTokenSig(uint64_t sig) noexcept
    {
        if (sig == 0ull) {
            return 0ull;
        }
        uint64_t f = sig ^ 0x9E3779B97F4A7C15ull;
        if (f == 0ull || f == sig) {
            f = (sig ^ 0x517CC1B727220A95ull) | 1ull;
        }
        return f;
    }

    static constexpr uint64_t ComputeEvictedTokenSig(uint64_t sig) noexcept
    {
        if (sig == 0ull) {
            return 0ull;
        }
        uint64_t e = sig ^ 0xD6E8FEB86659FD93ull;
        if (e == 0ull || e == sig || e == ComputeFailedTokenSig(sig)) {
            e = (sig ^ 0xA0761D6478BD642Full) | 1ull;
        }
        return e;
    }

    static constexpr uint64_t ComputeDeferredPlaceholderTokenSig(uint64_t sig) noexcept
    {
        if (sig == 0ull) return 0ull;
        uint64_t placeholder = sig ^ 0x94D049BB133111EBull;
        const uint64_t failed = ComputeFailedTokenSig(sig);
        const uint64_t evicted = ComputeEvictedTokenSig(sig);
        while (placeholder == 0ull || placeholder == sig || placeholder == failed || placeholder == evicted) {
            ++placeholder;
        }
        return placeholder;
    }

    static constexpr uint64_t kCbvBaseSigMask = (uint64_t{1} << 40u) - 1ull;

public:
    static bool IsTokenSigMatched(const CpuMirrorToken& tok, uint64_t sig,
                                  uint64_t current) noexcept
    {
        return current == sig ||
            (sig != 0ull && tok.magic == kCpuMirrorTokenMagic &&
             UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
             current != 0ull && current != ComputeFailedTokenSig(sig) &&
             current != ComputeEvictedTokenSig(sig) &&
             (current & kCbvBaseSigMask) == (sig & kCbvBaseSigMask));
    }

private:
    static uint64_t ComputeCbvStateSig(const CpuMirrorToken& tok,
                                       const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc) noexcept;

    static uint64_t ComputeSamplerMirrorTokenSig(const SamplerMirrorToken& tok) noexcept
    {
        uint64_t w[2]{};
        std::memcpy(w, &tok, sizeof(w));
        uint64_t h = SplitMix64(w[0] ^ 0x534D5054534D5054ull);
        h = SplitMix64(h ^ w[1]);
        return (h == 0ull) ? 1ull : h;
    }

    class SamplerMirrorStore final {
    public:
        bool Intern(const D3D12_SAMPLER_DESC& desc, SamplerMirrorToken& outTok) noexcept;

        bool Lookup(const SamplerMirrorToken& tok, D3D12_SAMPLER_DESC& outDesc) const noexcept;

    private:
        struct Key {
            D3D12_SAMPLER_DESC desc{};
            bool operator==(const Key& other) const noexcept
            {
                return std::memcmp(&desc, &other.desc, sizeof(D3D12_SAMPLER_DESC)) == 0;
            }
        };

        static uint32_t HashKey32(const Key& key) noexcept;

        struct KeyHash {
            size_t operator()(const Key& key) const noexcept { return static_cast<size_t>(HashKey32(key)); }
        };

        mutable descriptor_bridge_detail::SrwLock lock_{};
        std::vector<D3D12_SAMPLER_DESC> entries_;
        std::unordered_map<Key, uint32_t, KeyHash> map_;
    };

    UINT SyncDirectMirroredSamplerRange(
        Heap& heap, UINT startSlot, UINT count, bool* outComplete = nullptr,
        bool includeStaging = false) const noexcept;

    static D3D12_SHADER_RESOURCE_VIEW_DESC NormalizeSrvDesc(const D3D12_SHADER_RESOURCE_VIEW_DESC& src) noexcept;

    static D3D12_UNORDERED_ACCESS_VIEW_DESC NormalizeUavDesc(const D3D12_UNORDERED_ACCESS_VIEW_DESC& src) noexcept;

    class CpuMirrorRecordStore {
        friend struct pc_compat::DescriptorBridgeTestAccess;

    public:
        static constexpr uint32_t kShardCount = 64u;
        static constexpr uint32_t kShardSoftCapacity = 16384u;
        // Ordinary IDs are one-based and must stay below the PendingRaw flag.
        static constexpr uint32_t kMaxShardSlots = (kPendingRawRecordFlag - 1u) / kShardCount;

        struct InternResult {
            uint32_t recordId = 0u;
            uint32_t generation = 0u;
            uint64_t contentHash = 0ull;
            bool ok = false;
            bool evicted = false;
        };
        struct LookupFailure {
            const char* stage = nullptr;
            uint32_t observedGeneration = 0u;
        };

        InternResult Intern(const MirrorViewKey& key,
                            std::atomic<uint64_t>& evictionEpoch,
                            ID3D12Resource* resource,
                            ID3D12Resource* counter,
                            const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                            const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                            const D3D12_SHADER_RESOURCE_VIEW_DESC* srvDesc,
                            const D3D12_UNORDERED_ACCESS_VIEW_DESC* uavDesc,
                            uint32_t encodedStride,
                            const DeferredUmaTexMirrorDesc* deferredUmaTex = nullptr,
                            const UavShadowEntry* uavShadow = nullptr,
                            bool referencedByPendingRaw = false,
                            UINT64 umaFallbackBufTitleVa = 0ull,
                            UINT64 initialTitleVa = 0ull,
                            bool protectFromCapacityEviction = false,
                            const UmaBackingSpan& umaBacking = {}) noexcept;

        std::shared_ptr<const MirrorViewRecord> Lookup(uint32_t recordId, uint32_t expectedGen,
                                                       LookupFailure* failure = nullptr) const noexcept;

        std::shared_ptr<const MirrorViewRecord> RevalidateStrong(
            const CpuMirrorToken& token) const noexcept;

        bool IsRecordLiveWithKind(uint32_t recordId, uint32_t expectedGen, uint8_t expectedKind) const noexcept;
        bool ProtectTitleRecord(const CpuMirrorToken& token) noexcept;

        bool ForgetResource(ID3D12Resource* resource,
                            bool allowComDeref = true,
                            bool* outRemovedPendingRaw = nullptr,
                            UINT64 projectionToken = 0ull) noexcept;

    private:
        struct SmallSlotSet {
            static constexpr uint32_t kSmallCap = 8u;
            static constexpr uint32_t kEmptySlot = UINT32_MAX;
            static constexpr uint32_t kTombstoneSlot = UINT32_MAX - 1u;
            std::array<uint32_t, kSmallCap> inlineItems{};
            uint32_t smallCount = 0u;
            std::vector<uint32_t> largeTable;
            uint32_t largeLive = 0u;
            uint32_t largeTombstones = 0u;
            mutable uint32_t scanHint = 0u;

            bool Empty() const noexcept
            {
                return largeTable.empty() ? (smallCount == 0u) : (largeLive == 0u);
            }

            void Insert(uint32_t slot);

            void Erase(uint32_t slot) noexcept;

            size_t CopyBatch(uint32_t* out, size_t maxOut, bool& outMore) const noexcept;

        private:
            static uint32_t HashSlot(uint32_t slot) noexcept
            {
                uint32_t x = slot + 0x9E3779B9u;
                x = (x ^ (x >> 16u)) * 0x85EBCA6Bu;
                x = (x ^ (x >> 13u)) * 0xC2B2AE35u;
                return x ^ (x >> 16u);
            }

            void RehashLarge(size_t newCap);
        };

        static uint32_t EncodeRecordId(uint32_t shardIdx, uint32_t localSlot) noexcept
        {
            return ((localSlot << 6u) | (shardIdx & (kShardCount - 1u))) + 1u;
        }

        template<class KeyPtr>
        static void AddKeySlotLocked(std::unordered_map<KeyPtr, SmallSlotSet>& indexMap,
                                     std::type_identity_t<KeyPtr> keyPtr,
                                     uint32_t localSlot)
        {
            if (!keyPtr) {
                return;
            }
            indexMap[keyPtr].Insert(localSlot);
        }

        template<class KeyPtr>
        static void RemoveKeySlotLocked(std::unordered_map<KeyPtr, SmallSlotSet>& indexMap,
                                        std::type_identity_t<KeyPtr> keyPtr,
                                        uint32_t localSlot) noexcept
        {
            if (!keyPtr) {
                return;
            }
            const auto idxIt = indexMap.find(keyPtr);
            if (idxIt == indexMap.end()) {
                return;
            }
            idxIt->second.Erase(localSlot);
            if (idxIt->second.Empty()) {
                indexMap.erase(idxIt);
            }
        }

        static constexpr uint32_t kNoFreeSlot = UINT32_MAX;
        static constexpr uint32_t kDedupTombstone = UINT32_MAX - 1u;

        struct DedupBucket {
            uint64_t hash = 0ull;
            uint32_t localSlot = kNoFreeSlot;
        };

        struct Slot {
            std::shared_ptr<const MirrorViewRecord> record;
            MirrorViewKey key{};
            uint32_t generation = 0u;
            uint32_t next = kNoFreeSlot; // Free list while vacant, eviction queue while eligible.
            uint32_t previousEvictable = kNoFreeSlot;
        };

        struct Shard {
            mutable descriptor_bridge_detail::SrwLock lock;
            std::atomic<uint32_t> liveCount{0u};
            // IDs are indices, not addresses. Allocate only as records are
            // issued, and keep generation history for recycled IDs.
            std::vector<Slot> slots;
            std::vector<DedupBucket> dedupTable;
            uint32_t dedupLive = 0u;
            uint32_t dedupTombstones = 0u;
            std::unordered_map<const ID3D12Resource*, SmallSlotSet> resourceIndex;
            std::unordered_map<const ScarlettResourceLazyHandle*, SmallSlotSet> lazyIndex;
            std::unordered_map<UINT64, SmallSlotSet> projectionIndex;
            uint32_t freeHead = kNoFreeSlot;
            uint32_t evictableHead = kNoFreeSlot;
            uint32_t evictableTail = kNoFreeSlot;
            uint32_t evictableCount = 0u;

            bool IsEvictable(uint32_t index) const noexcept {
                return index == evictableHead || slots[index].previousEvictable != kNoFreeSlot;
            }
            void AddEvictable(uint32_t index) noexcept;
            void RemoveEvictable(uint32_t index) noexcept;
            void ReleaseSlot(uint32_t index) noexcept;
        };

        static uint32_t FindDedupLocked(const Shard& shard, const MirrorViewKey& key, uint64_t hash) noexcept;
        static void RehashDedupLocked(Shard& shard, size_t newCap);
        static void InsertDedupLocked(Shard& shard, uint64_t hash, uint32_t localSlot);
        static void EraseDedupLocked(Shard& shard, uint32_t targetSlot, uint64_t hash) noexcept;

        static void AddRecordToIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot);

        static void RemoveRecordFromIndicesLocked(Shard& shard, const MirrorViewRecord& rec, uint32_t localSlot) noexcept;

        static bool ShardHasMatchLocked(const Shard& shard,
                                        const ID3D12Resource* resource,
                                        const ID3D12Resource* unwrapped,
                                        const ScarlettResourceLazyHandle* lazyPtr) noexcept;

        std::array<Shard, kShardCount> shards_{};
    };

    // Bridge-level 64-shard O(1) reverse index mapping native ID3D12Resource* -> (Heap*, slot)
    // for all strong NativeView entries stored across Heap::viewStripes_.
    // Lock hierarchy (strict): mutex_ -> ViewStripe::mutex -> heapMutex_ -> NativeViewResIndexShard::lock (leaf).
    static constexpr uint32_t kNativeViewResIndexShards = 64u;

    struct NativeViewResIndexEntry {
        Heap* heap = nullptr;
        UINT slot = 0u;

        bool operator==(const NativeViewResIndexEntry& other) const noexcept
        {
            return heap == other.heap && slot == other.slot;
        }
    };

    struct NativeViewResIndexEntryHash {
        size_t operator()(const NativeViewResIndexEntry& entry) const noexcept
        {
            uint64_t h = SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(entry.heap)));
            h ^= SplitMix64(static_cast<uint64_t>(entry.slot) + 0x9E3779B97F4A7C15ull);
            return static_cast<size_t>(h);
        }
    };

    struct NativeViewSlotSet {
        static constexpr uint32_t kSmallCap = 4u;
        std::array<NativeViewResIndexEntry, kSmallCap> inlineItems{};
        uint32_t smallCount = 0u;
        uint32_t directCount = 0u;
        std::unique_ptr<std::unordered_set<NativeViewResIndexEntry, NativeViewResIndexEntryHash>> large;

        bool Empty() const noexcept
        {
            return large ? large->empty() : (smallCount == 0u);
        }

        uint32_t TotalCount() const noexcept
        {
            const size_t n = large ? large->size() : static_cast<size_t>(smallCount);
            return (n > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(n);
        }

        bool Insert(const NativeViewResIndexEntry& entry);

        bool Erase(const NativeViewResIndexEntry& entry) noexcept;

        size_t CopyBatch(NativeViewResIndexEntry* out, size_t maxOut, bool& outMore) const noexcept;
        void CopyAll(std::vector<NativeViewResIndexEntry>& out) const;
    };

    using NativeViewResourceMap = std::unordered_map<const ID3D12Resource*, NativeViewSlotSet>;

    struct NativeViewResIndexShard {
        mutable descriptor_bridge_detail::SrwLock lock;
        NativeViewResourceMap entries;
        // A native resource lives in exactly one of these maps. Classify it
        // after the backing has published its migration tracking tag.
        NativeViewResourceMap trackedEntries;
        std::unordered_map<UINT64, NativeViewSlotSet> projectedEntries;
    };

    static NativeViewResourceMap& NativeViewResources(NativeViewResIndexShard& shard,
        const ID3D12Resource* resource) noexcept;

    NativeViewResIndexShard& NativeViewResIndexShardFor(const ID3D12Resource* resource) const noexcept
    {
        const uint64_t h = SplitMix64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resource)));
        return nativeViewResIndex_[static_cast<size_t>(h & (kNativeViewResIndexShards - 1u))];
    }

    NativeViewResIndexShard& NativeViewProjectionIndexShardFor(UINT64 token) const noexcept
    {
        const uint64_t h = SplitMix64(token);
        return nativeViewResIndex_[static_cast<size_t>(h & (kNativeViewResIndexShards - 1u))];
    }

    void AddNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const;

    void RemoveNativeViewIndexEntryLocked(const ID3D12Resource* res, Heap* heap, UINT slot) const noexcept;
    void AddNativeViewProjectionLocked(UINT64 token, Heap* heap, UINT slot) const;
    void RemoveNativeViewProjectionLocked(UINT64 token, Heap* heap, UINT slot) const noexcept;
    void AddNativeViewUmaTitleVaLocked(const UmaBackingSpan& backing, Heap* heap, UINT slot) const;
    void RemoveNativeViewUmaTitleVaLocked(const UmaBackingSpan& backing, Heap* heap, UINT slot) const noexcept;

    void IndexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const;

    void UnindexNativeViewLocked(Heap* heap, UINT slot, const NativeView& view) const noexcept;

    std::shared_ptr<const NativeView> CommitNativeViewSlotLocked(
        Heap& heap,
        UINT index,
        std::unordered_map<UINT, std::shared_ptr<const NativeView>>::iterator entry,
        std::shared_ptr<const NativeView> newView) const;

    std::shared_ptr<const NativeView> StoreNativeViewLocked(
        Heap& heap, UINT index, std::shared_ptr<NativeView> newView) const;

    std::shared_ptr<const NativeView> StoreNativeViewLocked(
        Heap& heap, UINT index, std::shared_ptr<const NativeView> newView) const;

    std::shared_ptr<const NativeView> ResetNativeViewLocked(Heap& heap, UINT index) const noexcept;

    bool PurgeNativeViewResource(
        ID3D12Resource* resource,
        bool allowComDeref = true,
        bool enqueueRebind = true,
        UINT64 projectionToken = 0ull) const noexcept;

    CpuMirrorRecordStore* EnsureCpuMirrorStore() noexcept;

    static bool IsValidCbvDesc(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept
    {
        constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        return desc.BufferLocation != 0ull &&
            desc.BufferLocation % alignment == 0ull &&
            desc.SizeInBytes != 0u && desc.SizeInBytes <= maxBytes &&
            desc.SizeInBytes % alignment == 0u &&
            desc.BufferLocation <= UINT64_MAX - desc.SizeInBytes;
    }

    static bool IsStageableUnalignedCbvDesc(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept
    {
        constexpr UINT maxBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        if (desc.BufferLocation == 0ull || desc.SizeInBytes == 0u) {
            return false;
        }
        const UINT cappedSize = (std::min)(desc.SizeInBytes, maxBytes);
        return desc.BufferLocation <= UINT64_MAX - cappedSize;
    }

    HRESULT RestageCbv(UINT64 srcAddr, UINT srcSize, D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
                       CbvSnapshotPtr& outSnapshot) const noexcept;

    bool StageUnalignedCbvToScratch(UINT64 srcAddr,
                                    UINT srcSize,
                                    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
                                    CbvSnapshotPtr& outSnapshot) const noexcept;

    static uint32_t CbvTokenCheck(const CpuMirrorToken& tok) noexcept
    {
        uint64_t hash = SplitMix64(tok.cbv.gpuVa);
        hash = SplitMix64(hash ^ tok.cbv.titleAddr);
        hash = SplitMix64(hash ^ ((uint64_t{tok.cbv.titleSize} << 32u) | tok.cbv.alignedSize));
        const auto check = static_cast<uint32_t>(hash & 0x0FFFFFFFu);
        return check != 0u ? check : 1u;
    }

public:
    static CpuMirrorToken BuildCbvMirrorToken(const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc,
                                             UINT64 titleAddr, UINT titleSize) noexcept
    {
        CpuMirrorToken tok{};
        tok.magic = kCpuMirrorTokenMagic;
        tok.cbv.gpuVa = desc.BufferLocation;
        tok.cbv.alignedSize = desc.SizeInBytes;
        tok.cbv.titleSize = titleSize;
        tok.cbv.titleAddr = titleAddr;
        // The title can copy these 32 bytes while a descriptor is being updated.
        // Reject mixed payloads before handing a native GPU VA and size to D3D12.
        tok.kindAndGen = PackKindAndGen(kCpuMirrorKindCbv, CbvTokenCheck(tok));
        return tok;
    }

private:
    enum class SrvMirrorTokenUsage : uint8_t { Title, PendingRawCache, PendingRawTitle };

    bool InternSrvMirrorToken(ID3D12Resource* resource,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken,
                              const UavShadowEntry* uavShadow = nullptr,
                              SrvMirrorTokenUsage usage = SrvMirrorTokenUsage::Title,
                              UINT64 umaFallbackBufTitleVa = 0ull,
                              UINT64 initialTitleVa = 0ull,
                              UINT64 projectionToken = 0ull,
                              const UmaBackingSpan& umaBacking = {},
                              UINT64 textureTitleAddr = 0ull) const noexcept;

    bool InternUavMirrorToken(ID3D12Resource* resource,
                              ID3D12Resource* counter,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                              UINT encodedStride,
                              CpuMirrorToken& outToken,
                              const UavShadowEntry* uavShadow = nullptr,
                              bool referencedByPendingRaw = false,
                              UINT64 initialTitleVa = 0ull,
                              UINT64 projectionToken = 0ull,
                              UINT64 counterProjectionToken = 0ull,
                              bool protectFromCapacityEviction = true,
                              UINT64 textureTitleAddr = 0ull) const noexcept;

    bool InternLazySrvMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc,
                                  UINT encodedStride,
                                  CpuMirrorToken& outToken,
                                  bool protectFromCapacityEviction = true) const noexcept;

    bool InternLazyUavMirrorToken(const std::shared_ptr<ScarlettResourceLazyHandle>& lazyHandle,
                                  const std::shared_ptr<ScarlettResourceLazyHandle>& counterLazyHandle,
                                  ID3D12Resource* eagerCounter,
                                  const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc,
                                  UINT encodedStride,
                                  CpuMirrorToken& outToken,
                                  bool protectFromCapacityEviction = true) const noexcept;

    bool InternDeferredUmaTexMirrorToken(const DeferredUmaTexMirrorDesc& deferredDesc,
                                         CpuMirrorToken& outToken,
                                         bool protectFromCapacityEviction = true) const noexcept;

    HRESULT WriteConstantBufferViewImpl(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                        D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                        UINT64 cbvTitleAddr,
                                        UINT cbvTitleSize, CbvSnapshotPtr snapshot);

    struct SlotBufferAccessInfo {
        ID3D12Resource* nativeBuffer = nullptr;
        ID3D12Resource* counterBuffer = nullptr;
        UINT64 bindingToken = 0ull;
        UINT64 titleBaseAddr = 0ull;
        UINT64 byteOffset = 0ull;
        UINT64 byteLength = 0ull;
        uint32_t elementStride = 0u;
        uint16_t flags = 0u; // d3d12_internal::ResourceAccessFlags
        uint8_t isTextureView = 0u;
        uint8_t unresolved = 0u;
        // Publication-time texture/UAV facts for TableResourceAccessSummary:
        // one GetDesc snapshot (nativeDesc) reused by AppendSlotAccessToSummary
        // and carried in the overflow cache, so consumers never re-fetch it.
        ID3D12Resource* textureResource = nullptr;
        UINT64 textureTitleAddr = 0ull;
        D3D12_RESOURCE_DESC nativeDesc{};
        bool hasNativeDesc = false;
        bool hasUavParse = false;
        bool uavIsBufferView = false;
        bool uavFetchedResourceDesc = false;
        bool uavRangeValid = false;
        UINT64 uavElemBytes = 0ull;
        UINT64 uavBeginBytes = 0ull;
        UINT64 uavRawSpanBytes = 0ull;
    };

    static SlotBufferAccessInfo BuildSlotBufferAccessFromSrv(
        ID3D12Resource* retainedRes,
        const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
        const UavShadowEntry& shadowEntry,
        const BufferViewProjection& projection,
        bool hasUnresolvedSource = false) noexcept;

    static SlotBufferAccessInfo BuildSlotBufferAccessFromUav(
        ID3D12Resource* retainedRes,
        ID3D12Resource* retainedCounter,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc,
        const UavShadowEntry& shadowEntry,
        const BufferViewProjection& projection) noexcept;

    static void AppendSlotAccessToSummary(
        UINT relSlot,
        const SlotBufferAccessInfo& slotInfo,
        const ScarlettResourceAddressRegistry* registry,
        bool regQuiescent,
        d3d12_internal::TableResourceAccessSummary& summary);

    struct OverflowMatMeta {
        CpuMirrorRecordStore::LookupFailure recordFailure{};
        uint8_t resolvedKind = 0u;
        bool isDeferredUmaTex = false;
        bool isLazyAliasCandidate = false;
        bool suppressOverflowCache = false;
        bool hasUavWrittenRange = false;
        bool hasPendingVaEpoch = false;
        uint16_t pendingVaShard = kPendingRawVaShardGlobal;
        uint8_t pendingVaEpochMode = kPendingRawEpochModeTopology;
        uint64_t pendingVaEpoch = 0ull;
        // Set only when an eager PendingRaw view and its RAW twin were emitted
        // without a mutable binding or a fallible shadow.
        uint32_t pendingPublicationRecordId = 0u;
        uint32_t pendingPublicationKindAndGen = 0u;
        uint32_t resolvedRecordId = 0u;
        uint32_t resolvedKindAndGen = 0u;
        uint64_t uavMarkBegin = 0ull;
        uint64_t uavMarkEnd = 0ull;
        UmaBackingSpan umaBacking{};
        std::weak_ptr<const void> recordLifetime{};
    };

    bool MaterializeCpuMirrorTokenIntoSlot(const CpuMirrorToken& tok,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstVis,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstStaging,
                                           ComPtr<ID3D12Resource>& outRetainedRes,
                                           ComPtr<ID3D12Resource>& outRetainedCounter,
                                           uint32_t& outEncodedStride,
                                           UavShadowEntry* outShadowEntry = nullptr,
                                           D3D12_SHADER_RESOURCE_VIEW_DESC* outSrvDesc = nullptr,
                                           bool halfViewOverride = false,
                                           const Heap* rawTwinHeap = nullptr,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis = {},
                                           D3D12_CPU_DESCRIPTOR_HANDLE dstRawStaging = {},
                                           ComPtr<ID3D12Resource>* outExtraShadowRes = nullptr,
                                           CbvSnapshotPtr* outCbvSnapshot = nullptr,
                                           uint64_t* outTitleVa = nullptr,
                                           UavShadowEntry* outRawTwinShadowEntry = nullptr,
                                           OverflowMatMeta* outOverflowMeta = nullptr,
                                           D3D12_UNORDERED_ACCESS_VIEW_DESC* outUavDesc = nullptr,
                                           BufferViewProjection* outProjection = nullptr,
                                           bool deferBufferUavMark = false) const noexcept;

    static uint64_t ComputeBufferRangeTitleVa(
        ID3D12Resource* source, UINT64 byteOffset,
        const ScarlettResourceAddressRegistry* resourceRegistry) noexcept;
    static void SetNativeViewShadowSource(NativeView& view, const UavShadowEntry& shadow) noexcept;

    struct BridgeSharedLockGuard final {
        const ScarlettDescriptorBridge& owner;
        bool acquired = false;
        const ScarlettDescriptorBridge* prevOwner = nullptr;
        uint32_t prevDepth = 0u;

        explicit BridgeSharedLockGuard(const ScarlettDescriptorBridge& bridge) noexcept
            : owner(bridge)
        {
            auto& st = ThreadSharedLockState();
            prevOwner = st.owner;
            prevDepth = st.depth;
            if (st.owner == &bridge && st.depth > 0u) {
                ++st.depth;
            } else {
                bridge.mutex_.lock_shared();
                acquired = true;
                st.owner = &bridge;
                st.depth = 1u;
            }
        }

        ~BridgeSharedLockGuard() noexcept
        {
            auto& st = ThreadSharedLockState();
            if (acquired) {
                st.owner = prevOwner;
                st.depth = prevDepth;
                owner.mutex_.unlock_shared();
            } else if (st.depth > 0u) {
                --st.depth;
            }
        }

        BridgeSharedLockGuard(const BridgeSharedLockGuard&) = delete;
        BridgeSharedLockGuard& operator=(const BridgeSharedLockGuard&) = delete;

    private:
        struct State {
            const ScarlettDescriptorBridge* owner = nullptr;
            uint32_t depth = 0u;
        };
        static State& ThreadSharedLockState() noexcept
        {
            thread_local State s{};
            return s;
        }
    };

    bool PreMaterializeDeferredUmaTexToken(const CpuMirrorToken& tok,
                                           ComPtr<ID3D12Resource>& outRes,
                                           D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc,
                                           UINT64* outTitleAddr = nullptr,
                                           bool allowCreate = true,
                                           HRESULT* outHr = nullptr,
                                           UINT64* outBackingBytes = nullptr) const noexcept;

    bool IsRestageableCbvToken(const CpuMirrorToken& tok) const noexcept
    {
        return tok.magic == kCpuMirrorTokenMagic &&
            UnpackKind(tok.kindAndGen) == kCpuMirrorKindCbv &&
            tok.cbv.titleAddr != 0ull &&
            tok.cbv.titleSize != 0u;
    }

    bool SyncDirectMirroredSlot(Heap& heap, UINT slot, const CpuMirrorToken& tok,
                                uint64_t sigOverride = 0ull,
                                uint64_t pendingSeq = 0ull,
                                bool rematerializeIfUninit = false,
                                bool allowDeferredTexCreate = true,
                                uint64_t resolvedGuardEpoch = 0ull,
                                uint16_t resolvedGuardShard = kPendingRawVaShardGlobal) const noexcept;

    ID3D12Resource* GetOrCreateLazyUavTagBuffer(UINT64& outMaxSlots) noexcept;

    // Content-deduplicated paged store for PendingRaw descriptors with Clock recycling.
    // Packing (generation, slotIdx) into the high 32 bits of PendingRaw seq keeps
    // copied PendingRaw tokens resolvable across staging overwrites without a hard OOM ceiling.
    // Uses open-addressed flat dedup tables (64 shards, growing geometrically from
    // 2048 up to 16384 entries per touched shard) backed by 4096-slot paged chunks.
    class PendingRawHistoryStore final {
    public:
        static constexpr size_t kShardCount = 64u;
        static constexpr size_t kInitialShardSlots = 1024u;
        static constexpr size_t kShardSlots = 8192u;
        static constexpr size_t kShardSlotMask = kShardSlots - 1u;
        static constexpr size_t kMaxProbe = 16u;
        static constexpr size_t kChunkShift = 12u;
        static constexpr size_t kChunkSize = size_t{1} << kChunkShift;
        static constexpr size_t kChunkMask = kChunkSize - 1u;
        static constexpr size_t kMaxChunks = 128u; // Up to 524,288 active raw descriptors (~88 MiB max vs 352 MiB).
        static constexpr uint32_t kSlotBits = 19u;
        static constexpr size_t kMaxSlots = size_t{1} << kSlotBits;
        static constexpr size_t kSlotMask = kMaxSlots - 1u;
        static constexpr uint32_t kGenMask = 0x1FFFu; // 13-bit non-zero generation [1..8191].
        static constexpr size_t kClockWords = kMaxSlots / 64u;
        static constexpr size_t kEntryStripes = 256u;
        static_assert(kMaxSlots == kMaxChunks * kChunkSize, "PendingRawHistoryStore slot geometry mismatch");

        enum FastResolvedClass : uint8_t {
            kFastClassUnknown = 0u,
            kFastClassNotBuffer = 1u,
            kFastClassBufferSrv = 2u,
            kFastClassNull = 3u,
        };

        struct FastResolvedEntry {
            std::atomic<uint64_t> ver{0ull}; // even = quiescent, odd = writer active
            std::atomic<uint64_t> epoch{0ull};
            std::atomic<uint64_t> contentHash{0ull};
            std::atomic<uint32_t> contentId{0u};
            std::atomic<uint32_t> kindAndGen{0u};
            std::atomic<uint32_t> recordId{0u};
            std::atomic<uint32_t> encodedStride{0u};
            std::atomic<uint32_t> metaPacked{0u}; // guardShard[0..15] | epochMode[16..19] | vaShard[20..27] | state[28..31]
            std::atomic<uint32_t> classPacked{0u}; // fastClass[0..7] | nullRetryBucket[8..15]
        };

        PendingRawHistoryStore() = default;
        ~PendingRawHistoryStore() noexcept;
        PendingRawHistoryStore(const PendingRawHistoryStore&) = delete;
        PendingRawHistoryStore& operator=(const PendingRawHistoryStore&) = delete;

        uint32_t InternContent(bool isUav, const void* resBytes, uint8_t resLen,
                               const void* viewBytes, uint8_t viewLen,
                               uint64_t precomputedHash = 0ull) noexcept;

        bool Lookup(uint64_t seq, Heap::PendingRawSlot& outSlot) const noexcept;

        bool TryLookupMaterializedState(uint64_t seq, const ScarlettDescriptorBridge& bridge,
                                        uint8_t& outState, CpuMirrorToken& outToken,
                                        PendingRawEpochStamp* outStamp = nullptr) const noexcept;

        bool TryFastInspectBufferSrv(uint64_t seq, const ScarlettDescriptorBridge& bridge,
                                     uint8_t& outFastClass, CpuMirrorToken& outToken,
                                     PendingRawEpochStamp* outStamp = nullptr) const noexcept;

        bool UpdateMaterialized(uint64_t seq, bool ok, const CpuMirrorToken& realToken,
                                const ScarlettDescriptorBridge& bridge,
                                const PendingRawEpochStamp& stamp,
                                uint8_t fastClass = kFastClassUnknown) noexcept;

        uint8_t* AcquireDecodeClaimPtr(uint64_t seq) noexcept;

        bool ResetToPending(uint64_t seq) noexcept;

        uint64_t RecycledCount() const noexcept { return recycledCount_.load(std::memory_order_acquire); }

    private:
        struct DedupEntry {
            std::atomic<uint64_t> tag{0ull};
            std::atomic<uint32_t> contentId{0u};
            uint32_t pad = 0u;
        };
        static_assert(sizeof(DedupEntry) == 16u, "DedupEntry must be 16 bytes");

        struct DedupShard {
            mutable descriptor_bridge_detail::SrwLock lock{};
            DedupEntry* table = nullptr; // protected by lock (shared read, unique write)
            uint32_t slotMask = 0u;      // capacity - 1 (0 when table == nullptr)
            uint32_t entryCount = 0u;
            uint32_t evictCursor = 0u;
            uint32_t pad0_ = 0u;
            uint8_t pad_[64u - sizeof(descriptor_bridge_detail::SrwLock) -
                         sizeof(DedupEntry*) - 16u]{};
        };
        static_assert(sizeof(DedupShard) == 64u, "DedupShard must span one cache line");

        struct EntryStripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
            uint8_t pad_[64u - sizeof(descriptor_bridge_detail::SrwLock)]{};
        };
        static_assert(sizeof(EntryStripe) == 64u, "EntryStripe must span one cache line");

        static constexpr uint32_t EncodeContentId(uint32_t slotIdx, uint32_t gen) noexcept
        {
            return ((gen & kGenMask) << kSlotBits) | (slotIdx & static_cast<uint32_t>(kSlotMask));
        }
        static constexpr size_t DecodeSlotIdx(uint32_t contentId) noexcept
        {
            return static_cast<size_t>(contentId) & kSlotMask;
        }
        static constexpr uint32_t DecodeGen(uint32_t contentId) noexcept
        {
            return (contentId >> kSlotBits) & kGenMask;
        }

        bool MatchesContentId(uint32_t id, uint8_t uavFlag,
                              const void* resBytes, uint8_t resLen,
                              const void* viewBytes, uint8_t viewLen) const noexcept;

        Heap::PendingRawSlot* EnsureChunk(size_t chunkIdx) noexcept;
        FastResolvedEntry* EnsureFastChunk(size_t chunkIdx) noexcept;
        std::atomic<uint64_t>* EnsureClockBits() noexcept;
        void TouchClockBit(size_t slotIdx) const noexcept;

        std::atomic<uint32_t> nextFreshSlot_{0u};
        std::atomic<uint32_t> clockHand_{0u};
        std::atomic<uint64_t> recycledCount_{0ull};
        std::atomic<std::atomic<uint64_t>*> clockBits_{nullptr};
        uint8_t allocStatePad_[64u - 2u * sizeof(std::atomic<uint32_t>) - sizeof(std::atomic<uint64_t>) - sizeof(std::atomic<std::atomic<uint64_t>*>)]{};
        static inline std::atomic<uint64_t> s_nextInstanceId_{1ull};
        const uint64_t instanceId_ = s_nextInstanceId_.fetch_add(1ull, std::memory_order_relaxed);
        std::mutex chunkAllocMutex_;
        std::array<std::atomic<Heap::PendingRawSlot*>, kMaxChunks> chunks_{};
        std::array<std::atomic<FastResolvedEntry*>, kMaxChunks> fastChunks_{};
        std::array<DedupShard, kShardCount> dedupShards_{};
        std::array<EntryStripe, kEntryStripes> entryStripes_{};
    };

    // 16-shard SRW-locked bounded pool of offset-0 DEFAULT shadow buffers for unaligned
    // RAW/typed/structured views (4,096 total slots, 128 MiB budget) with power-of-2
    // Sharded lock-striped shadow pool for unaligned RAW buffer SRVs with geometric
    // DEFAULT ID3D12Heap CreatePlacedResource sub-allocation (4 -> 8 -> 16 MiB slabs,
    // 64 KiB..4 MiB placed buckets), power-of-2 idle recycling, and lock-free per-shard
    // 256-bit Bloom filters.
    // Strict lock hierarchy (0 nested locks):
    // - placedHeapLock_ is NEVER acquired while holding shard.lock or freeBuckets_[b].lock,
    //   and is NEVER held across device->CreateHeap or device->CreatePlacedResource.
    // - freeBuckets_[b].lock is NEVER acquired while holding shard.lock.
    class UnalignedRawBufferShadowPool final {
    public:
        static constexpr size_t kShardCount = 16u;
        static constexpr size_t kMaxEntriesPerShard = 256u;
        static constexpr size_t kMaxEntries = kShardCount * kMaxEntriesPerShard;
        static constexpr size_t kMaxRetiredBatch = kMaxEntriesPerShard * 2u;
        static constexpr UINT64 kMinLogicalBytes = 4096ull;
        static constexpr UINT64 kMinPlacedBytes = 65536ull; // D3D12 buffer placement alignment
        static constexpr UINT64 kMaxPlacedBufBytes = 8ull * 1024ull * 1024ull;
        static constexpr UINT64 kMaxPlacedHeapBytes = 48ull * 1024ull * 1024ull;
        static constexpr UINT64 kMaxSingleBytes = 16ull * 1024ull * 1024ull;
        // No fixed total-bytes admission cliff: residency is bounded by the
        // per-shard entry cap, the placed-heap cap, the idle committed pool
        // cap and real allocation failure. The physical memory account only
        // records bytes; it never admits or rejects.
        static constexpr UINT64 kMaxIdlePoolBytes = 12ull * 1024ull * 1024ull;
        static constexpr UINT64 kLargePlacedClassBytes = 512ull * 1024ull;
        static constexpr size_t kBucketCount = 9u;  // 64 KiB .. 16 MiB
        static constexpr size_t kBloomWords = 4u;   // 256-bit lock-free filter per shard

        bool GetOrCreate(ID3D12Device* device, ID3D12Resource* srcRes, UINT64 startBytes, UINT64 spanBytes,
                         bool allowUav, ComPtr<ID3D12Resource>& outShadow, bool poolOwned) noexcept
        {
            outShadow.Reset();
            (void)allowUav;
            if (!device || !srcRes || !spanBytes || spanBytes > kMaxSingleBytes) return false;
            const UINT64 aligned = (spanBytes + 255ull) & ~255ull;
            if (!aligned || aligned > kMaxSingleBytes) return false;
            {
                uint64_t prevMax = maxSpanBytes_.load(std::memory_order_relaxed);
                while (aligned > prevMax &&
                       !maxSpanBytes_.compare_exchange_weak(
                           prevMax, aligned, std::memory_order_relaxed, std::memory_order_relaxed)) {
                }
            }
            const UINT64 logicalBytes = LogicalBytesFor(aligned);
            const UINT64 allocWidth = AllocBucketBytesFor(aligned);
            const size_t bucketIdx = BucketIndexFor(allocWidth);
            const Key key{srcRes, startBytes, aligned};
            const size_t shardIdx = KeyHash{}(key) & (kShardCount - 1u);
            Shard& shard = shards_[shardIdx];
            {
                std::shared_lock<descriptor_bridge_detail::SrwLock> readLock(shard.lock);
                if (auto it = shard.entries.find(key); it != shard.entries.end() && it->second.shadow) {
                    const uint64_t cur = shard.clock.load(std::memory_order_relaxed);
                    if (it->second.lastUse.load(std::memory_order_relaxed) != cur) {
                        it->second.lastUse.store(cur, std::memory_order_relaxed);
                    }
                    if (poolOwned && !it->second.poolOwned.load(std::memory_order_relaxed)) {
                        it->second.poolOwned.store(true, std::memory_order_release);
                    }
                    hits_.fetch_add(1ull, std::memory_order_relaxed);
                    outShadow = it->second.shadow;
                    return true;
                }
            }

            // Fast recycle path: pop an idle buffer from the matching 64 KiB..16 MiB bucket (~50 ns).
            ComPtr<ID3D12Resource> created;
            bool createdIsPlaced = false;
            if (TryPopFreeBucket(bucketIdx, allocWidth, created, createdIsPlaced)) {
                recycled_.fetch_add(1ull, std::memory_order_relaxed);
            }
            // Reclaim exclusively-owned detached shadows (poolOwned or placed) into freeBuckets_
            // BEFORE creating new placed/committed resources so forgotten shadows recycle immediately.
            if (!created && detachedTotal_.load(std::memory_order_acquire) != 0ull) {
                for (size_t offset = 0u; offset < kShardCount && !created; ++offset) {
                    Shard& s = shards_[(shardIdx + offset) & (kShardCount - 1u)];
                    if (s.detachedCountAtomic.load(std::memory_order_acquire) == 0u) continue;
                    std::array<RetiredItem, kMaxRetiredBatch> reclaimed{};
                    size_t reclaimedCount = 0u;
                    {
                        std::unique_lock<descriptor_bridge_detail::SrwLock> slock(s.lock);
                        ReclaimDetachedShardLocked(s, reclaimed, reclaimedCount);
                    }
                    if (reclaimedCount != 0u) {
                        RecycleOrReleaseRetired(reclaimed, reclaimedCount);
                        if (TryPopFreeBucket(bucketIdx, allocWidth, created, createdIsPlaced)) {
                            recycled_.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
            }
            // Fast placed-heap path: user-mode CreatePlacedResource on geometric DEFAULT ID3D12Heap slabs (~1-3 us).
            if (!created && allocWidth <= kMaxPlacedBufBytes) {
                if (TryCreatePlacedBuffer(device, allocWidth, created)) {
                    createdIsPlaced = true;
                    placed_.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            // Before falling back to WDDM CreateCommittedResource, recycle an idle
            // exclusively-owned cached shadow of the same bucket width from shard.entries (~50 ns).
            if (!created && TryRecycleExclusiveEntry(shardIdx, allocWidth, created, createdIsPlaced)) {
                recycled_.fetch_add(1ull, std::memory_order_relaxed);
            }
            // If placed heaps are exhausted by idle entries of OTHER bucket sizes (bucket-mix shift),
            // evict exclusively-owned non-poolOwned entries + reclaim unused heaps once, then retry placed.
            if (!created && allocWidth <= kMaxPlacedBufBytes && EvictExclusiveEntriesForReclaim()) {
                if (TryCreatePlacedBuffer(device, allocWidth, created)) {
                    createdIsPlaced = true;
                    placed_.fetch_add(1ull, std::memory_order_relaxed);
                }
            }
            // Fallback for > 8 MiB or when placed-heap budget is exhausted.
            if (!created) {
                const D3D12_HEAP_PROPERTIES heapProps{
                    D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                    D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                const D3D12_RESOURCE_DESC resDesc{
                    D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, allocWidth, 1u, 1u, 1u,
                    DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                if (FAILED(device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &resDesc,
                        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                    return false;
                }
                pc_compat::pool_core::AttachPhysicalAccountTag(
                    created.Get(), allocWidth, pc_compat::pool_core::PoolBudgetKind::Internal);
                createdIsPlaced = false;
                committed_.fetch_add(1ull, std::memory_order_relaxed);
            }

            const UINT64 accountedBytes = createdIsPlaced ? logicalBytes : allocWidth;

            std::array<RetiredItem, kMaxRetiredBatch> evicted{};
            size_t evictedCount = 0u;
            bool returnExisting = false;
            {
                std::unique_lock<descriptor_bridge_detail::SrwLock> writeLock(shard.lock);
                if (auto it = shard.entries.find(key); it != shard.entries.end() && it->second.shadow) {
                    const uint64_t cur = shard.clock.load(std::memory_order_relaxed);
                    if (it->second.lastUse.load(std::memory_order_relaxed) != cur) {
                        it->second.lastUse.store(cur, std::memory_order_relaxed);
                    }
                    if (poolOwned && !it->second.poolOwned.load(std::memory_order_relaxed)) {
                        it->second.poolOwned.store(true, std::memory_order_release);
                    }
                    hits_.fetch_add(1ull, std::memory_order_relaxed);
                    outShadow = it->second.shadow;
                    returnExisting = true;
                } else {
                    // Entry-cap eviction only: no byte budget remains to
                    // chase, and active shadows are never exclusive, so a
                    // byte-driven scan could only repeat the same failure.
                    EvictShardLocked(shard, (std::numeric_limits<UINT64>::max)(),
                                     kMaxEntriesPerShard - 1u, true, true, evicted, evictedCount);
                    if (shard.entries.size() + shard.poolOwnedDetachedCount < kMaxEntriesPerShard) {
                        try {
                            auto [insIt, inserted] = shard.entries.try_emplace(key);
                            if (inserted) {
                                const uint64_t tick = shard.clock.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                                insIt->second.shadow = created;
                                insIt->second.logicalBytes = accountedBytes;
                                insIt->second.allocWidth = allocWidth;
                                insIt->second.isPlaced = createdIsPlaced;
                                insIt->second.lastUse.store(tick, std::memory_order_relaxed);
                                insIt->second.poolOwned.store(poolOwned, std::memory_order_release);
                                MarkSrcBloomLocked(shard, srcRes);
                                shard.entryCount.store(static_cast<uint32_t>(shard.entries.size()),
                                                       std::memory_order_release);
                                liveBytes_.fetch_add(accountedBytes, std::memory_order_release);
                            }
                        } catch (...) {
                        }
                    }
                }
            }
            RecycleOrReleaseRetired(evicted, evictedCount);
            if (returnExisting) {
                static_cast<void>(TryPushFreeBucket(bucketIdx, allocWidth, createdIsPlaced, created));
                return true;
            }
            outShadow = std::move(created);
            return true;
        }

        bool ForgetResource(ID3D12Resource* srcRes, ID3D12Resource* unwrappedAlt = nullptr) noexcept
        {
            if (!srcRes) return false;
            const bool checkAlt = (unwrappedAlt != nullptr && unwrappedAlt != srcRes);
            bool removed = false;
            for (Shard& shard : shards_) {
                if (shard.entryCount.load(std::memory_order_acquire) == 0u) continue;
                if (!ShardBloomMayContain(shard, srcRes) &&
                    (!checkAlt || !ShardBloomMayContain(shard, unwrappedAlt))) {
                    continue;
                }
                std::array<RetiredItem, kMaxRetiredBatch> dropped{};
                size_t dropCount = 0u;
                {
                    std::unique_lock<descriptor_bridge_detail::SrwLock> writeLock(shard.lock);
                    if (shard.detachedCount > 0u && dropCount < dropped.size()) {
                        ReclaimDetachedShardLocked(shard, dropped, dropCount);
                    }
                    bool erasedInShard = false;
                    for (auto it = shard.entries.begin(); it != shard.entries.end();) {
                        if (it->first.srcRes == srcRes ||
                            (checkAlt && it->first.srcRes == unwrappedAlt)) {
                            const bool isPoolOwned = it->second.poolOwned.load(std::memory_order_acquire);
                            const UINT64 lBytes = it->second.logicalBytes;
                            const UINT64 aWidth = it->second.allocWidth;
                            const bool placed = it->second.isPlaced;
                            if ((isPoolOwned || placed) && it->second.shadow &&
                                pool_core::IsComExclusivelyOwned(it->second.shadow.Get())) {
                                SubAtomicBytes(liveBytes_, lBytes);
                                if (dropCount < dropped.size()) {
                                    dropped[dropCount++] = RetiredItem{
                                        std::move(it->second.shadow), aWidth, true, placed};
                                }
                            } else if ((isPoolOwned || placed) && it->second.shadow &&
                                       shard.detachedCount < kMaxEntriesPerShard) {
                                // Retain non-exclusive placed/poolOwned shadows until COM refcount drops
                                // to 1 so placed heap bump slots recycle back into freeBuckets_.
                                if (!isPoolOwned) {
                                    SubAtomicBytes(liveBytes_, lBytes);
                                } else {
                                    ++shard.poolOwnedDetachedCount;
                                }
                                shard.detached[shard.detachedCount++] = DetachedItem{
                                    std::move(it->second.shadow),
                                    isPoolOwned ? lBytes : 0ull,
                                    aWidth,
                                    placed,
                                    isPoolOwned};
                                shard.detachedCountAtomic.store(
                                    static_cast<uint32_t>(shard.detachedCount), std::memory_order_release);
                                detachedTotal_.fetch_add(1ull, std::memory_order_release);
                            } else {
                                SubAtomicBytes(liveBytes_, lBytes);
                                if (dropCount < dropped.size()) {
                                    dropped[dropCount++] = RetiredItem{
                                        std::move(it->second.shadow), aWidth, !isPoolOwned, placed};
                                }
                            }
                            it = shard.entries.erase(it);
                            erasedInShard = true;
                            removed = true;
                        } else {
                            ++it;
                        }
                    }
                    if (erasedInShard) {
                        RebuildSrcBloomLocked(shard);
                    }
                    shard.entryCount.store(static_cast<uint32_t>(shard.entries.size()),
                                           std::memory_order_release);
                }
                RecycleOrReleaseRetired(dropped, dropCount);
            }
            return removed;
        }

        UINT64 TrimTo(UINT64 targetBytes) noexcept
        {
            const UINT64 before = LiveBytes();
            const bool fullTeardown = (targetBytes == 0ull);
            if (!fullTeardown && before <= targetBytes) {
                ReclaimUnusedPlacedHeaps();
                return 0ull;
            }
            DrainFreeBucketsTo(targetBytes, fullTeardown);
            for (Shard& shard : shards_) {
                if (!fullTeardown && LiveBytes() <= targetBytes) break;
                if (shard.entryCount.load(std::memory_order_acquire) == 0u &&
                    shard.detachedCountAtomic.load(std::memory_order_acquire) == 0u) continue;
                std::array<RetiredItem, kMaxRetiredBatch> retired{};
                size_t count = 0u;
                {
                    std::unique_lock<descriptor_bridge_detail::SrwLock> writeLock(shard.lock);
                    EvictShardLocked(shard, targetBytes, kMaxEntriesPerShard, false, !fullTeardown, retired, count);
                    if (fullTeardown && shard.detachedCount > 0u) {
                        for (size_t i = 0u; i < shard.detachedCount; ++i) {
                            auto& item = shard.detached[i];
                            if (item.logicalBytes != 0ull) {
                                SubAtomicBytes(liveBytes_, item.logicalBytes);
                            }
                            if (item.shadow && count < retired.size()) {
                                retired[count++] = RetiredItem{
                                    std::move(item.shadow), item.allocWidth, false, item.isPlaced};
                            }
                            item = {};
                        }
                        SubAtomicBytes(detachedTotal_, shard.detachedCount);
                        shard.detachedCount = 0u;
                        shard.poolOwnedDetachedCount = 0u;
                        shard.detachedCountAtomic.store(0u, std::memory_order_release);
                    }
                }
                if (!fullTeardown) {
                    RecycleOrReleaseRetired(retired, count);
                }
            }
            if (fullTeardown) {
                DrainFreeBucketsTo(0ull, true);
            }
            ReclaimUnusedPlacedHeaps();
            const UINT64 after = LiveBytes();
            return (before > after) ? (before - after) : 0ull;
        }

        UINT64 LiveBytes() const noexcept { return liveBytes_.load(std::memory_order_acquire); }

        memory::UnalignedRawShadowCache::PoolStats SnapshotStats() const noexcept
        {
            return memory::UnalignedRawShadowCache::PoolStats{
                hits_.load(std::memory_order_relaxed),
                recycled_.load(std::memory_order_relaxed),
                placed_.load(std::memory_order_relaxed),
                committed_.load(std::memory_order_relaxed),
                evictFails_.load(std::memory_order_relaxed),
                maxSpanBytes_.load(std::memory_order_relaxed),
            };
        }

    private:
        struct Key {
            ID3D12Resource* srcRes = nullptr;
            UINT64 startBytes = 0ull;
            UINT64 alignedBytes = 0ull;
            bool operator==(const Key&) const noexcept = default;
        };
        struct KeyHash {
            size_t operator()(const Key& k) const noexcept
            {
                const uint64_t h = SplitMix64(reinterpret_cast<uintptr_t>(k.srcRes));
                return static_cast<size_t>(SplitMix64(SplitMix64(h ^ k.startBytes) ^ k.alignedBytes));
            }
        };
        struct Entry {
            ComPtr<ID3D12Resource> shadow;
            UINT64 logicalBytes = 0ull;
            UINT64 allocWidth = 0ull;
            bool isPlaced = false;
            std::atomic<uint64_t> lastUse{0ull};
            std::atomic<bool> poolOwned{false};
        };
        struct RetiredItem {
            ComPtr<ID3D12Resource> shadow;
            UINT64 allocWidth = 0ull;
            bool recycleEligible = false;
            bool isPlaced = false;
        };
        struct FreeItem {
            ComPtr<ID3D12Resource> res;
            bool isPlaced = false;
        };
        struct DetachedItem {
            ComPtr<ID3D12Resource> shadow;
            UINT64 logicalBytes = 0ull;
            UINT64 allocWidth = 0ull;
            bool isPlaced = false;
            bool poolOwned = false;
        };
        struct PlacedHeapChunk {
            ComPtr<ID3D12Heap> heap;
            UINT64 sizeBytes = 0ull;
            UINT64 offsetBytes = 0ull;
            bool isLargeClass = false;
        };
        struct Shard {
            mutable descriptor_bridge_detail::SrwLock lock{};
            std::unordered_map<Key, Entry, KeyHash> entries;
            std::array<DetachedItem, kMaxEntriesPerShard> detached{};
            size_t detachedCount = 0u;
            size_t poolOwnedDetachedCount = 0u;
            std::atomic<uint32_t> detachedCountAtomic{0u};
            mutable std::atomic<uint64_t> clock{1ull};
            std::atomic<uint32_t> entryCount{0u};
            std::array<std::atomic<uint64_t>, kBloomWords> srcBloom{};
        };
        struct FreeBucket {
            mutable descriptor_bridge_detail::SrwLock lock{};
            std::vector<FreeItem> items;
        };

        static UINT64 LogicalBytesFor(UINT64 aligned) noexcept
        {
            const UINT64 clamped = (aligned < kMinLogicalBytes) ? kMinLogicalBytes : aligned;
            return std::bit_ceil(clamped);
        }

        static UINT64 AllocBucketBytesFor(UINT64 aligned) noexcept
        {
            const UINT64 clamped = (aligned < kMinPlacedBytes) ? kMinPlacedBytes : aligned;
            return std::bit_ceil(clamped);
        }

        static size_t BucketIndexFor(UINT64 allocWidth) noexcept
        {
            const unsigned tz = static_cast<unsigned>(std::countr_zero(allocWidth));
            const size_t idx = (tz >= 16u) ? static_cast<size_t>(tz - 16u) : 0u;
            return (idx < kBucketCount) ? idx : (kBucketCount - 1u);
        }

        bool TryCreatePlacedBuffer(
            ID3D12Device* device, UINT64 allocWidth, ComPtr<ID3D12Resource>& outRes) noexcept
        {
            const bool isLargeClass = (allocWidth >= kLargePlacedClassBytes);
            ComPtr<ID3D12Heap> heap;
            UINT64 offset = 0ull;
            bool needNewHeap = false;
            UINT64 newChunkBytes = 0ull;
            auto tryReserveSlotOrPlanHeap = [&](bool& outBudgetExhausted) noexcept -> bool {
                outBudgetExhausted = false;
                std::unique_lock<descriptor_bridge_detail::SrwLock> lock(placedHeapLock_);
                if (placedDevice_ == nullptr) {
                    placedDevice_ = device;
                }
                if (placedDevice_ != device) {
                    return false;
                }
                for (auto& chunk : placedHeaps_) {
                    if (chunk.heap && chunk.isLargeClass == isLargeClass &&
                        chunk.offsetBytes + allocWidth <= chunk.sizeBytes) {
                        heap = chunk.heap;
                        offset = chunk.offsetBytes;
                        chunk.offsetBytes += allocWidth;
                        return true;
                    }
                }
                if (placedHeapBytes_ < kMaxPlacedHeapBytes) {
                    // Segregate small (64..256 KiB -> 4 MiB heaps) from large (512 KiB..8 MiB
                    // -> 8 MiB heaps) so tiny long-lived shadows never pin large heaps and
                    // empty 8 MiB heaps reclaim cleanly inside the 48 MiB L1 shadow budget.
                    const UINT64 geomSize = isLargeClass
                        ? (8ull * 1024ull * 1024ull)
                        : (4ull * 1024ull * 1024ull);
                    const UINT64 rem = kMaxPlacedHeapBytes - placedHeapBytes_;
                    if (rem >= allocWidth) {
                        newChunkBytes = (std::min)(geomSize, rem);
                        newChunkBytes = (std::max)(newChunkBytes, allocWidth);
                        newChunkBytes &= ~(kMinPlacedBytes - 1ull);
                        needNewHeap = (newChunkBytes >= allocWidth);
                        return true;
                    }
                }
                outBudgetExhausted = true;
                return true;
            };
            bool budgetExhausted = false;
            if (!tryReserveSlotOrPlanHeap(budgetExhausted)) {
                return false;
            }
            if (!heap && !needNewHeap && budgetExhausted) {
                // First reclaim any already-empty placed heaps without disturbing freeBuckets_.
                ReclaimUnusedPlacedHeaps();
                budgetExhausted = false;
                if (!tryReserveSlotOrPlanHeap(budgetExhausted)) {
                    return false;
                }
                // If still exhausted while >= 8 idle placed buffers are pinning heaps, drain
                // ONLY placed free-bucket items (preserving idle committed buffers!) before fallback.
                if (!heap && !needNewHeap && budgetExhausted &&
                    freePlacedItemCount_.load(std::memory_order_acquire) >= 8ull) {
                    DrainFreeBucketsPlacedOnly();
                    ReclaimUnusedPlacedHeaps();
                    budgetExhausted = false;
                    if (!tryReserveSlotOrPlanHeap(budgetExhausted)) {
                        return false;
                    }
                }
            }
            if (needNewHeap && !heap) {
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = newChunkBytes;
                hd.Properties = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                 D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
                hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
                ComPtr<ID3D12Heap> freshHeap;
                if (SUCCEEDED(device->CreateHeap(&hd, IID_PPV_ARGS(freshHeap.GetAddressOf()))) && freshHeap) {
                    pc_compat::pool_core::AttachPhysicalAccountTag(
                        freshHeap.Get(), newChunkBytes, pc_compat::pool_core::PoolBudgetKind::Internal);
                    std::unique_lock<descriptor_bridge_detail::SrwLock> lock(placedHeapLock_);
                    if (placedDevice_ == device && placedHeapBytes_ + newChunkBytes <= kMaxPlacedHeapBytes) {
                        try {
                            placedHeaps_.push_back(PlacedHeapChunk{freshHeap, newChunkBytes, allocWidth, isLargeClass});
                            placedHeapBytes_ += newChunkBytes;
                            heap = std::move(freshHeap);
                            offset = 0ull;
                        } catch (...) {}
                    }
                }
            }
            if (!heap) {
                return false;
            }
            const D3D12_RESOURCE_DESC resDesc{
                D3D12_RESOURCE_DIMENSION_BUFFER, 0ull, allocWidth, 1u, 1u, 1u,
                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            ComPtr<ID3D12Resource> created;
            if (FAILED(device->CreatePlacedResource(
                    heap.Get(), offset, &resDesc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(created.GetAddressOf()))) || !created) {
                return false;
            }
            static constexpr GUID kPlacedResourceParentHeapGuid{
                0x4ae1ef3au, 0x5e49u, 0x4e52u, {0x9du, 0x97u, 0x19u, 0x17u, 0x6du, 0xb3u, 0x08u, 0xe7u}};
            if (FAILED(created->SetPrivateDataInterface(kPlacedResourceParentHeapGuid, heap.Get()))) {
                return false;
            }
            outRes = std::move(created);
            return true;
        }

        bool ReclaimUnusedPlacedHeaps() noexcept
        {
            std::vector<ComPtr<ID3D12Heap>> retiredHeaps;
            bool reclaimedAny = false;
            std::unique_lock<descriptor_bridge_detail::SrwLock> lock(placedHeapLock_);
            for (auto it = placedHeaps_.begin(); it != placedHeaps_.end();) {
                if (!it->heap || pool_core::IsComExclusivelyOwned(it->heap.Get())) {
                    placedHeapBytes_ = (placedHeapBytes_ >= it->sizeBytes)
                        ? (placedHeapBytes_ - it->sizeBytes) : 0ull;
                    try { retiredHeaps.push_back(std::move(it->heap)); } catch (...) {}
                    it = placedHeaps_.erase(it);
                    reclaimedAny = true;
                } else {
                    ++it;
                }
            }
            return reclaimedAny;
        }

        bool TryRecycleExclusiveEntry(
            size_t startShard, UINT64 targetAllocWidth,
            ComPtr<ID3D12Resource>& outRes, bool& outIsPlaced) noexcept
        {
            for (size_t offset = 0u; offset < kShardCount; ++offset) {
                Shard& s = shards_[(startShard + offset) & (kShardCount - 1u)];
                if (s.entryCount.load(std::memory_order_acquire) == 0u) continue;
                std::unique_lock<descriptor_bridge_detail::SrwLock> slock(s.lock);
                auto oldest = s.entries.end();
                uint64_t oldestUse = UINT64_MAX;
                for (auto it = s.entries.begin(); it != s.entries.end(); ++it) {
                    if (it->second.allocWidth == targetAllocWidth &&
                        !it->second.poolOwned.load(std::memory_order_acquire) &&
                        it->second.shadow &&
                        pool_core::IsComExclusivelyOwned(it->second.shadow.Get())) {
                        const uint64_t u = it->second.lastUse.load(std::memory_order_relaxed);
                        if (oldest == s.entries.end() || u < oldestUse) {
                            oldest = it;
                            oldestUse = u;
                        }
                    }
                }
                if (oldest != s.entries.end()) {
                    outRes = std::move(oldest->second.shadow);
                    outIsPlaced = oldest->second.isPlaced;
                    SubAtomicBytes(liveBytes_, oldest->second.logicalBytes);
                    s.entries.erase(oldest);
                    RebuildSrcBloomLocked(s);
                    s.entryCount.store(static_cast<uint32_t>(s.entries.size()),
                                       std::memory_order_release);
                    return true;
                }
            }
            return false;
        }

        bool EvictExclusiveEntriesForReclaim() noexcept
        {
            // Throttle fruitless full-pool scans when all placed heaps are pinned by
            // live buffers (retry every 32 misses or immediately if placed free items exist).
            if (freePlacedItemCount_.load(std::memory_order_acquire) == 0ull) {
                uint64_t skip = placedReclaimThrottle_.load(std::memory_order_relaxed);
                while (skip != 0ull) {
                    if (placedReclaimThrottle_.compare_exchange_weak(
                            skip, skip - 1ull, std::memory_order_relaxed, std::memory_order_relaxed)) {
                        if (skip > 1ull) {
                            return false;
                        }
                        break;
                    }
                }
            }
            bool evictedAny = false;
            for (Shard& s : shards_) {
                if (s.entryCount.load(std::memory_order_acquire) == 0u) continue;
                std::array<ComPtr<ID3D12Resource>, kMaxEntriesPerShard> toDrop{};
                size_t dropCount = 0u;
                {
                    std::unique_lock<descriptor_bridge_detail::SrwLock> slock(s.lock);
                    bool erasedInShard = false;
                    for (auto it = s.entries.begin(); it != s.entries.end();) {
                        // Only evict placed entries; destroying non-placed committed buffers
                        // can never free a placed heap and would defeat committed recycling.
                        if (it->second.isPlaced &&
                            !it->second.poolOwned.load(std::memory_order_acquire) &&
                            it->second.shadow &&
                            pool_core::IsComExclusivelyOwned(it->second.shadow.Get())) {
                            SubAtomicBytes(liveBytes_, it->second.logicalBytes);
                            if (dropCount < toDrop.size()) {
                                toDrop[dropCount++] = std::move(it->second.shadow);
                            }
                            it = s.entries.erase(it);
                            erasedInShard = true;
                            evictedAny = true;
                        } else {
                            ++it;
                        }
                    }
                    if (erasedInShard) {
                        RebuildSrcBloomLocked(s);
                        s.entryCount.store(static_cast<uint32_t>(s.entries.size()),
                                           std::memory_order_release);
                    }
                }
            }
            const bool hadPlacedFree = (freePlacedItemCount_.load(std::memory_order_acquire) != 0ull);
            if (!evictedAny && !hadPlacedFree) {
                placedReclaimThrottle_.store(32ull, std::memory_order_relaxed);
                return false;
            }
            if (hadPlacedFree) {
                DrainFreeBucketsPlacedOnly();
            }
            const bool reclaimed = ReclaimUnusedPlacedHeaps();
            placedReclaimThrottle_.store(reclaimed ? 0ull : 32ull, std::memory_order_relaxed);
            return reclaimed;
        }

        static void ComputeSrcBloomBits(
            const ID3D12Resource* res, size_t& w0, uint64_t& m0, size_t& w1, uint64_t& m1) noexcept
        {
            const uint64_t h = SplitMix64(reinterpret_cast<uintptr_t>(res));
            const uint32_t b0 = static_cast<uint32_t>(h >> 56u);
            const uint32_t b1 = static_cast<uint32_t>((h >> 48u) & 0xFFu);
            w0 = static_cast<size_t>(b0 >> 6u);
            m0 = uint64_t{1} << (b0 & 63u);
            w1 = static_cast<size_t>(b1 >> 6u);
            m1 = uint64_t{1} << (b1 & 63u);
        }

        static void MarkSrcBloomLocked(Shard& shard, const ID3D12Resource* res) noexcept
        {
            if (!res) return;
            size_t w0 = 0u, w1 = 0u;
            uint64_t m0 = 0ull, m1 = 0ull;
            ComputeSrcBloomBits(res, w0, m0, w1, m1);
            if ((shard.srcBloom[w0].load(std::memory_order_relaxed) & m0) == 0ull) {
                shard.srcBloom[w0].fetch_or(m0, std::memory_order_release);
            }
            if ((shard.srcBloom[w1].load(std::memory_order_relaxed) & m1) == 0ull) {
                shard.srcBloom[w1].fetch_or(m1, std::memory_order_release);
            }
        }

        static bool ShardBloomMayContain(const Shard& shard, const ID3D12Resource* res) noexcept
        {
            if (!res) return false;
            size_t w0 = 0u, w1 = 0u;
            uint64_t m0 = 0ull, m1 = 0ull;
            ComputeSrcBloomBits(res, w0, m0, w1, m1);
            return (shard.srcBloom[w0].load(std::memory_order_acquire) & m0) != 0ull &&
                   (shard.srcBloom[w1].load(std::memory_order_acquire) & m1) != 0ull;
        }

        static void RebuildSrcBloomLocked(Shard& shard) noexcept
        {
            std::array<uint64_t, kBloomWords> next{};
            for (const auto& kv : shard.entries) {
                if (!kv.first.srcRes) continue;
                size_t w0 = 0u, w1 = 0u;
                uint64_t m0 = 0ull, m1 = 0ull;
                ComputeSrcBloomBits(kv.first.srcRes, w0, m0, w1, m1);
                next[w0] |= m0;
                next[w1] |= m1;
            }
            for (size_t w = 0u; w < kBloomWords; ++w) {
                shard.srcBloom[w].store(next[w], std::memory_order_release);
            }
        }

        static void SubAtomicBytes(std::atomic<UINT64>& target, UINT64 bytes) noexcept
        {
            UINT64 cur = target.load(std::memory_order_acquire);
            for (;;) {
                const UINT64 next = (cur > bytes) ? (cur - bytes) : 0ull;
                if (target.compare_exchange_weak(
                        cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return;
                }
            }
        }

        bool TryPopFreeBucket(
            size_t bucketIdx, UINT64 allocWidth, ComPtr<ID3D12Resource>& outRes, bool& outIsPlaced) noexcept
        {
            if (freeItemCount_.load(std::memory_order_acquire) == 0ull) return false;
            auto& bucket = freeBuckets_[bucketIdx];
            std::unique_lock<descriptor_bridge_detail::SrwLock> lock(bucket.lock);
            if (bucket.items.empty()) return false;
            FreeItem popped = std::move(bucket.items.back());
            bucket.items.pop_back();
            SubAtomicBytes(freeItemCount_, 1ull);
            if (popped.isPlaced) {
                SubAtomicBytes(freePlacedItemCount_, 1ull);
            } else {
                SubAtomicBytes(idleCommittedBytes_, allocWidth);
                SubAtomicBytes(liveBytes_, allocWidth);
            }
            outRes = std::move(popped.res);
            outIsPlaced = popped.isPlaced;
            return outRes != nullptr;
        }

        bool TryPushFreeBucket(
            size_t bucketIdx, UINT64 allocWidth, bool isPlaced, ComPtr<ID3D12Resource>& res) noexcept
        {
            if (!res || allocWidth == 0ull) return false;
            if (!pool_core::IsComExclusivelyOwned(res.Get())) return false;
            if (!isPlaced) {
                if (allocWidth > kMaxIdlePoolBytes ||
                    idleCommittedBytes_.load(std::memory_order_acquire) + allocWidth > kMaxIdlePoolBytes) {
                    return false;
                }
            }
            auto& bucket = freeBuckets_[bucketIdx];
            std::unique_lock<descriptor_bridge_detail::SrwLock> lock(bucket.lock);
            if (!isPlaced &&
                idleCommittedBytes_.load(std::memory_order_acquire) + allocWidth > kMaxIdlePoolBytes) {
                return false;
            }
            try {
                bucket.items.push_back(FreeItem{std::move(res), isPlaced});
            } catch (...) {
                return false;
            }
            freeItemCount_.fetch_add(1ull, std::memory_order_release);
            if (isPlaced) {
                freePlacedItemCount_.fetch_add(1ull, std::memory_order_release);
            } else {
                idleCommittedBytes_.fetch_add(allocWidth, std::memory_order_release);
                liveBytes_.fetch_add(allocWidth, std::memory_order_release);
            }
            return true;
        }

        void RecycleOrReleaseRetired(std::array<RetiredItem, kMaxRetiredBatch>& items, size_t count) noexcept
        {
            for (size_t i = 0u; i < count; ++i) {
                auto& item = items[i];
                if (!item.shadow) continue;
                if (item.recycleEligible && item.allocWidth >= kMinPlacedBytes) {
                    static_cast<void>(TryPushFreeBucket(
                        BucketIndexFor(item.allocWidth), item.allocWidth, item.isPlaced, item.shadow));
                }
                item.shadow.Reset();
            }
        }

        void DrainFreeBucketsPlacedOnly() noexcept
        {
            if (freePlacedItemCount_.load(std::memory_order_acquire) == 0ull) return;
            for (size_t idx = 0u; idx < kBucketCount; ++idx) {
                if (freePlacedItemCount_.load(std::memory_order_acquire) == 0ull) break;
                std::vector<ComPtr<ID3D12Resource>> toRelease;
                {
                    auto& bucket = freeBuckets_[idx];
                    std::unique_lock<descriptor_bridge_detail::SrwLock> lock(bucket.lock);
                    size_t dst = 0u;
                    for (size_t i = 0u; i < bucket.items.size(); ++i) {
                        if (!bucket.items[i].isPlaced) {
                            if (dst != i) bucket.items[dst] = std::move(bucket.items[i]);
                            ++dst;
                        } else {
                            SubAtomicBytes(freeItemCount_, 1ull);
                            SubAtomicBytes(freePlacedItemCount_, 1ull);
                            try { toRelease.push_back(std::move(bucket.items[i].res)); } catch (...) {}
                        }
                    }
                    bucket.items.resize(dst);
                }
            }
        }

        void DrainFreeBucketsTo(UINT64 targetBytes, bool includePlaced) noexcept
        {
            if (freeItemCount_.load(std::memory_order_acquire) == 0ull) return;
            if (!includePlaced && (idleCommittedBytes_.load(std::memory_order_acquire) == 0ull ||
                                   LiveBytes() <= targetBytes)) {
                return;
            }
            for (size_t b = kBucketCount; b > 0u; --b) {
                if (!includePlaced && LiveBytes() <= targetBytes) break;
                const size_t idx = b - 1u;
                const UINT64 allocWidth = kMinPlacedBytes << idx;
                std::vector<ComPtr<ID3D12Resource>> toRelease;
                {
                    auto& bucket = freeBuckets_[idx];
                    std::unique_lock<descriptor_bridge_detail::SrwLock> lock(bucket.lock);
                    if (includePlaced) {
                        while (!bucket.items.empty()) {
                            FreeItem it = std::move(bucket.items.back());
                            bucket.items.pop_back();
                            SubAtomicBytes(freeItemCount_, 1ull);
                            if (it.isPlaced) {
                                SubAtomicBytes(freePlacedItemCount_, 1ull);
                            } else {
                                SubAtomicBytes(idleCommittedBytes_, allocWidth);
                                SubAtomicBytes(liveBytes_, allocWidth);
                            }
                            try { toRelease.push_back(std::move(it.res)); } catch (...) {}
                        }
                    } else {
                        size_t dst = 0u;
                        for (size_t i = 0u; i < bucket.items.size(); ++i) {
                            if (bucket.items[i].isPlaced || LiveBytes() <= targetBytes) {
                                if (dst != i) bucket.items[dst] = std::move(bucket.items[i]);
                                ++dst;
                            } else {
                                SubAtomicBytes(freeItemCount_, 1ull);
                                SubAtomicBytes(idleCommittedBytes_, allocWidth);
                                SubAtomicBytes(liveBytes_, allocWidth);
                                try { toRelease.push_back(std::move(bucket.items[i].res)); } catch (...) {}
                            }
                        }
                        bucket.items.resize(dst);
                    }
                }
            }
        }

        void ReclaimDetachedShardLocked(
            Shard& shard,
            std::array<RetiredItem, kMaxRetiredBatch>& reclaimed,
            size_t& reclaimedCount) noexcept
        {
            size_t i = 0u;
            while (i < shard.detachedCount && reclaimedCount < reclaimed.size()) {
                auto& item = shard.detached[i];
                if (!item.shadow || pool_core::IsComExclusivelyOwned(item.shadow.Get())) {
                    if (item.logicalBytes != 0ull) {
                        SubAtomicBytes(liveBytes_, item.logicalBytes);
                    }
                    if (item.poolOwned && shard.poolOwnedDetachedCount > 0u) {
                        --shard.poolOwnedDetachedCount;
                    }
                    if (item.shadow) {
                        reclaimed[reclaimedCount++] = RetiredItem{
                            std::move(item.shadow), item.allocWidth, true, item.isPlaced};
                    }
                    --shard.detachedCount;
                    if (i < shard.detachedCount) {
                        shard.detached[i] = std::move(shard.detached[shard.detachedCount]);
                    }
                    shard.detached[shard.detachedCount] = {};
                    SubAtomicBytes(detachedTotal_, 1ull);
                } else {
                    ++i;
                }
            }
            shard.detachedCountAtomic.store(
                static_cast<uint32_t>(shard.detachedCount), std::memory_order_release);
        }

        void EvictShardLocked(Shard& shard, UINT64 targetBytes, size_t targetEntries,
                              bool allowExternalOnSlotCap, bool allowRecycleOnSlotCap,
                              std::array<RetiredItem, kMaxRetiredBatch>& retired,
                              size_t& retiredCount) noexcept
        {
            if (shard.detachedCount > 0u) {
                ReclaimDetachedShardLocked(shard, retired, retiredCount);
            }
            bool evictedAny = false;
            while (LiveBytes() > targetBytes ||
                   shard.entries.size() + shard.poolOwnedDetachedCount > targetEntries) {
                auto oldest = shard.entries.end();
                uint64_t oldestUse = UINT64_MAX;
                bool isExclusive = false;
                for (auto it = shard.entries.begin(); it != shard.entries.end(); ++it) {
                    if (!it->second.poolOwned.load(std::memory_order_acquire) &&
                        it->second.shadow &&
                        pool_core::IsComExclusivelyOwned(it->second.shadow.Get())) {
                        const uint64_t u = it->second.lastUse.load(std::memory_order_relaxed);
                        if (oldest == shard.entries.end() || u < oldestUse) {
                            oldest = it;
                            oldestUse = u;
                            isExclusive = true;
                        }
                    }
                }
                if (oldest == shard.entries.end() && allowExternalOnSlotCap &&
                    LiveBytes() <= targetBytes &&
                    shard.entries.size() + shard.poolOwnedDetachedCount > targetEntries) {
                    for (auto it = shard.entries.begin(); it != shard.entries.end(); ++it) {
                        if (!it->second.poolOwned.load(std::memory_order_acquire) &&
                            it->second.shadow) {
                            const uint64_t u = it->second.lastUse.load(std::memory_order_relaxed);
                            if (oldest == shard.entries.end() || u < oldestUse) {
                                oldest = it;
                                oldestUse = u;
                                isExclusive = false;
                            }
                        }
                    }
                }
                if (oldest == shard.entries.end()) break;
                const UINT64 lBytes = oldest->second.logicalBytes;
                const UINT64 aWidth = oldest->second.allocWidth;
                const bool placed = oldest->second.isPlaced;
                if (!isExclusive && placed && allowRecycleOnSlotCap &&
                    oldest->second.shadow && shard.detachedCount < kMaxEntriesPerShard) {
                    shard.detached[shard.detachedCount++] = DetachedItem{
                        std::move(oldest->second.shadow), 0ull, aWidth, true, false};
                    shard.detachedCountAtomic.store(
                        static_cast<uint32_t>(shard.detachedCount), std::memory_order_release);
                    detachedTotal_.fetch_add(1ull, std::memory_order_release);
                } else {
                    const bool canRecycle = allowRecycleOnSlotCap && isExclusive &&
                        (placed || LiveBytes() <= targetBytes);
                    if (retiredCount < retired.size()) {
                        retired[retiredCount++] = RetiredItem{
                            std::move(oldest->second.shadow), aWidth, canRecycle, placed};
                    }
                }
                SubAtomicBytes(liveBytes_, lBytes);
                shard.entries.erase(oldest);
                evictedAny = true;
            }
            if (evictedAny) {
                RebuildSrcBloomLocked(shard);
            }
            shard.entryCount.store(static_cast<uint32_t>(shard.entries.size()),
                                   std::memory_order_release);
        }

        // Declare placedHeaps_ BEFORE freeBuckets_ and shards_ so placed buffers release before heaps.
        mutable descriptor_bridge_detail::SrwLock placedHeapLock_{};
        ID3D12Device* placedDevice_ = nullptr;
        std::vector<PlacedHeapChunk> placedHeaps_;
        UINT64 placedHeapBytes_ = 0ull;
        std::array<FreeBucket, kBucketCount> freeBuckets_{};
        std::array<Shard, kShardCount> shards_{};
        std::atomic<UINT64> liveBytes_{0ull};
        std::atomic<UINT64> idleCommittedBytes_{0ull};
        std::atomic<UINT64> freeItemCount_{0ull};
        std::atomic<UINT64> freePlacedItemCount_{0ull};
        std::atomic<UINT64> detachedTotal_{0ull};
        std::atomic<uint64_t> placedReclaimThrottle_{0ull};
        mutable std::atomic<uint64_t> hits_{0ull};
        mutable std::atomic<uint64_t> recycled_{0ull};
        mutable std::atomic<uint64_t> placed_{0ull};
        mutable std::atomic<uint64_t> committed_{0ull};
        mutable std::atomic<uint64_t> evictFails_{0ull};
        mutable std::atomic<uint64_t> maxSpanBytes_{0ull};
    };

    // Content-keyed, 4-way set-associative, 128-stripe SRW-locked CPU-only descriptor cache
    // for overflow ring-buffer token slots (srcSlot >= directLimit, non-CBV, non-half-view).
    // Uses a 64-slot lock-free CPU-only scratch heap so MaterializeCpuMirrorTokenIntoSlot runs
    // completely outside all stripe locks, plus lock-free per-stripe 512-bit Bloom filters and
    // a 64-entry recentPurged ring so PurgeOverflowResource skips non-matching stripes with
    // zero stripe locks AND never aborts concurrent fills for unrelated resources.
    // Lock hierarchy (strict): stripes[s].lock -> purgeRingLock (shared leaf on rare slow path).
    // PurgeOverflowResource releases purgeRingLock BEFORE acquiring any stripes[s].lock.
    struct OverflowDescriptorCache final {
        static constexpr uint32_t kSetCount = 8192u;
        static constexpr uint32_t kWays = 4u;
        static constexpr uint32_t kSlotCount = kSetCount * kWays;
        static constexpr uint32_t kStripeCount = 128u;
        static constexpr uint32_t kSetsPerStripe = kSetCount / kStripeCount;
        static constexpr uint32_t kScratchCount = 64u;
        static constexpr size_t kBloomWords = 8u; // 512-bit lock-free Bloom filter per stripe
        static constexpr size_t kPurgeRingSize = 64u;
        static_assert((kSetCount & (kSetCount - 1u)) == 0u, "kSetCount must be power of 2");
        static_assert((kWays & (kWays - 1u)) == 0u, "kWays must be power of 2");
        static_assert((kStripeCount & (kStripeCount - 1u)) == 0u, "kStripeCount must be power of 2");
        static_assert(kStripeCount == 128u, "stripeMask[2] assumes 128 stripes");
        static_assert(kSetsPerStripe == 64u, "stripe shift assumes 64 sets per stripe");
        static_assert((kPurgeRingSize & (kPurgeRingSize - 1u)) == 0u, "kPurgeRingSize must be power of 2");

        static constexpr uint8_t kFlagValid              = 1u << 0u;
        static constexpr uint8_t kFlagFailed             = 1u << 1u;
        static constexpr uint8_t kFlagIsPendingRaw       = 1u << 2u;
        static constexpr uint8_t kFlagIsDeferredUmaTex   = 1u << 3u;
        static constexpr uint8_t kFlagIsLazyAliasCand    = 1u << 4u;
        static constexpr uint8_t kFlagHasRawTwin         = 1u << 5u;
        static constexpr uint8_t kFlagHasUavWrittenRange = 1u << 6u;
        static constexpr uint8_t kFlagHasTitleVa         = 1u << 7u;

        struct Stripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
            std::atomic<uint32_t> activeCount{0u};
            std::atomic<uint32_t> pendingRawCount{0u};
            uint8_t pad[64u - sizeof(descriptor_bridge_detail::SrwLock) -
                        2u * sizeof(std::atomic<uint32_t>)]{};
            std::array<std::atomic<uint64_t>, kBloomWords> bloom{};
        };
        static_assert(sizeof(Stripe) == 128u, "OverflowDescriptorCache::Stripe must span two cache lines");

        struct Entry {
            uint64_t key0 = 0ull;
            uint64_t key1 = 0ull;
            uint64_t invEpoch = 0ull;
            uint64_t texEvictEpoch = 0ull;
            uint64_t topEpoch = 0ull;
            uint64_t lazyAliasEpoch = 0ull;
            uint64_t titleVa = 0ull;
            uint64_t uavMarkBegin = 0ull;
            uint64_t uavMarkEnd = 0ull;
            uint32_t encodedStride = 0u;
            uint8_t flags = 0u;
            uint8_t resolvedKind = 0u;
            uint16_t invVaShard = kPendingRawVaShardGlobal;
            uint32_t pendingPublicationRecordId = 0u;
            uint32_t pendingPublicationKindAndGen = 0u;
            uint32_t resolvedRecordId = 0u;
            uint32_t resolvedKindAndGen = 0u;
            std::shared_ptr<const std::atomic<bool>> retiredUmaBacking;
            ComPtr<ID3D12Resource> retainedRes;
            ComPtr<ID3D12Resource> retainedCounter;
            D3D12_UNORDERED_ACCESS_VIEW_DESC publishedUavDesc{};
            ComPtr<ID3D12Resource> extraRawShadowRes;
            UavShadowEntry shadowEntry{};
            UavShadowEntry rawTwinShadowEntry{};
            SlotBufferAccessInfo bufAccess{};
        };

        struct PurgedRecord {
            uint64_t seq = 0ull;
            uintptr_t ptr0 = 0u;
            uintptr_t ptr1 = 0u;
        };

        static constexpr uint32_t StripeForSet(uint32_t setIdx) noexcept { return setIdx >> 6u; }

        static void ComputeBloomBits(
            const ID3D12Resource* res, uint32_t& w0, uint64_t& m0, uint32_t& w1, uint64_t& m1) noexcept
        {
            const uint64_t h = SplitMix64(reinterpret_cast<uintptr_t>(res));
            const uint32_t b0 = static_cast<uint32_t>(h >> 55u);
            const uint32_t b1 = static_cast<uint32_t>((h >> 46u) & 0x1FFu);
            w0 = b0 >> 6u;
            m0 = uint64_t{1} << (b0 & 63u);
            w1 = b1 >> 6u;
            m1 = uint64_t{1} << (b1 & 63u);
        }

        static bool MarkResourceBloomBits(
            std::atomic<uint64_t>* words, const ID3D12Resource* res) noexcept
        {
            uint32_t w0 = 0u, w1 = 0u;
            uint64_t m0 = 0ull, m1 = 0ull;
            ComputeBloomBits(res, w0, m0, w1, m1);
            bool setAny = false;
            if ((words[w0].load(std::memory_order_relaxed) & m0) == 0ull) {
                words[w0].fetch_or(m0, std::memory_order_seq_cst);
                setAny = true;
            }
            if ((words[w1].load(std::memory_order_relaxed) & m1) == 0ull) {
                words[w1].fetch_or(m1, std::memory_order_seq_cst);
                setAny = true;
            }
            return setAny;
        }

        static bool ResourceBloomMayContain(
            const std::atomic<uint64_t>* words, const ID3D12Resource* res) noexcept
        {
            if (!res) return false;
            uint32_t w0 = 0u, w1 = 0u;
            uint64_t m0 = 0ull, m1 = 0ull;
            ComputeBloomBits(res, w0, m0, w1, m1);
            return (words[w0].load(std::memory_order_acquire) & m0) != 0ull &&
                   (words[w1].load(std::memory_order_acquire) & m1) != 0ull;
        }

        static bool MarkStripeBloomLocked(
            Stripe& stripe, const ID3D12Resource* const* ptrs, size_t count) noexcept
        {
            bool setAny = false;
            for (size_t i = 0u; i < count; ++i) {
                const ID3D12Resource* const p = ptrs[i];
                if (!p) continue;
                setAny = OverflowDescriptorCache::MarkResourceBloomBits(
                    stripe.bloom.data(), p) || setAny;
            }
            return setAny;
        }

        static bool StripeBloomMayContain(const Stripe& stripe, const ID3D12Resource* res) noexcept
        {
            return OverflowDescriptorCache::ResourceBloomMayContain(stripe.bloom.data(), res);
        }

        // Replacement policy for one set; caller holds the stripe lock.
        static uint32_t SelectVictimWay(
            const Entry* setEntries, uint64_t key0, uint64_t key1, uint8_t* setVictimToggle) noexcept
        {
            uint32_t victimWay = kWays;
            uint32_t emptyWay = kWays;
            for (uint32_t w = 0u; w < kWays; ++w) {
                const auto& curE = setEntries[w];
                if ((curE.flags & kFlagValid) == 0u) {
                    if (emptyWay == kWays) emptyWay = w;
                } else if (curE.key0 == key0 && curE.key1 == key1) {
                    victimWay = w;
                    break;
                }
            }
            if (victimWay == kWays) {
                if (emptyWay < kWays) {
                    victimWay = emptyWay;
                } else {
                    const uint8_t nextToggle = static_cast<uint8_t>((*setVictimToggle + 1u) & (kWays - 1u));
                    *setVictimToggle = nextToggle;
                    victimWay = static_cast<uint32_t>(nextToggle);
                }
            }
            return victimWay;
        }

        void RebuildStripeBloomLocked(uint32_t stripeIdx) noexcept
        {
            if (stripeIdx >= kStripeCount || !entries) return;
            constexpr uint32_t kSlotsPerStripe = kSetsPerStripe * kWays;
            const uint32_t start = stripeIdx * kSlotsPerStripe;
            const uint32_t end = start + kSlotsPerStripe;
            // Compute locally and publish word-by-word so live resource bits never drop to 0.
            std::array<uint64_t, kBloomWords> next{};
            for (uint32_t slot = start; slot < end; ++slot) {
                const auto& e = entries[slot];
                if ((e.flags & kFlagValid) == 0u) continue;
                const ID3D12Resource* const raw[7] = {
                    e.retainedRes.Get(),
                    e.retainedCounter.Get(),
                    e.extraRawShadowRes.Get(),
                    e.shadowEntry.shadowResource.Get(),
                    e.shadowEntry.sourceNativeResource.Get(),
                    e.rawTwinShadowEntry.shadowResource.Get(),
                    e.rawTwinShadowEntry.sourceNativeResource.Get()
                };
                for (const ID3D12Resource* p : raw) {
                    if (!p) continue;
                    uint32_t w0 = 0u, w1 = 0u;
                    uint64_t m0 = 0ull, m1 = 0ull;
                    ComputeBloomBits(p, w0, m0, w1, m1);
                    next[w0] |= m0;
                    next[w1] |= m1;
                }
            }
            auto& stripe = stripes[stripeIdx];
            for (size_t w = 0u; w < kBloomWords; ++w) {
                stripe.bloom[w].store(next[w], std::memory_order_release);
            }
        }

        uint64_t RecordPurgedResource(const ID3D12Resource* p0, const ID3D12Resource* p1) noexcept
        {
            const uintptr_t u0 = reinterpret_cast<uintptr_t>(p0);
            const uintptr_t u1 = reinterpret_cast<uintptr_t>(p1);
            uint64_t nextSeq = 0ull;
            {
                std::unique_lock<descriptor_bridge_detail::SrwLock> lock(purgeRingLock);
                nextSeq = purgeSeq.load(std::memory_order_relaxed) + 1ull;
                recentPurged[nextSeq & (kPurgeRingSize - 1u)] = PurgedRecord{nextSeq, u0, u1};
                purgeSeq.store(nextSeq, std::memory_order_seq_cst);
            }
            std::atomic_thread_fence(std::memory_order_seq_cst);
            return nextSeq;
        }

        bool WasAnyResourcePurgedSince(
            uint64_t snapSeq, const ID3D12Resource* const* ptrs, size_t count) const noexcept
        {
            const uint64_t fastCur = purgeSeq.load(std::memory_order_seq_cst);
            if (fastCur == snapSeq) return false;
            if (count == 0u) return false;
            std::shared_lock<descriptor_bridge_detail::SrwLock> lock(purgeRingLock);
            const uint64_t cur = purgeSeq.load(std::memory_order_acquire);
            if (cur == snapSeq) return false;
            if (cur - snapSeq > kPurgeRingSize) return true;
            for (uint64_t s = snapSeq + 1ull; s <= cur; ++s) {
                const auto& rec = recentPurged[s & (kPurgeRingSize - 1u)];
                if (rec.seq != s) return true;
                for (size_t i = 0u; i < count; ++i) {
                    const uintptr_t u = reinterpret_cast<uintptr_t>(ptrs[i]);
                    if (u != 0u && (u == rec.ptr0 || u == rec.ptr1)) return true;
                }
            }
            return false;
        }

        bool EnsureRawTwinHeaps(ID3D12Device* device) noexcept
        {
            if (rawTwinStart.load(std::memory_order_acquire) != 0ull) return true;
            if (!device || descIncrement == 0u) return false;
            std::lock_guard<std::mutex> lock(rawTwinInitMutex);
            if (rawTwinStart.load(std::memory_order_acquire) != 0ull) return true;
            D3D12_DESCRIPTOR_HEAP_DESC mainDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlotCount,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            D3D12_DESCRIPTOR_HEAP_DESC scratchDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kScratchCount,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            ComPtr<ID3D12DescriptorHeap> rawMain, rawScratch;
            if (FAILED(device->CreateDescriptorHeap(&mainDesc, IID_PPV_ARGS(rawMain.GetAddressOf()))) ||
                !rawMain ||
                FAILED(device->CreateDescriptorHeap(&scratchDesc, IID_PPV_ARGS(rawScratch.GetAddressOf()))) ||
                !rawScratch) {
                return false;
            }
            const UINT64 mainStart = rawMain->GetCPUDescriptorHandleForHeapStart().ptr;
            const UINT64 scrStart = rawScratch->GetCPUDescriptorHandleForHeapStart().ptr;
            if (mainStart == 0ull || scrStart == 0ull) return false;
            rawTwinHeap = std::move(rawMain);
            scratchRawHeap = std::move(rawScratch);
            scratchRawStart.store(scrStart, std::memory_order_release);
            rawTwinStart.store(mainStart, std::memory_order_release);
            return true;
        }

        uint32_t AcquireScratchSlot() noexcept
        {
            uint64_t mask = scratchFreeMask.load(std::memory_order_acquire);
            while (mask != 0ull) {
                const uint32_t bit = static_cast<uint32_t>(std::countr_zero(mask));
                const uint64_t bitMask = uint64_t{1} << bit;
                if (scratchFreeMask.compare_exchange_weak(
                        mask, mask & ~bitMask,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return bit;
                }
            }
            return UINT32_MAX;
        }

        void ReleaseScratchSlot(uint32_t bit) noexcept
        {
            if (bit < kScratchCount) {
                scratchFreeMask.fetch_or(uint64_t{1} << bit, std::memory_order_release);
            }
        }

        D3D12_CPU_DESCRIPTOR_HANDLE SlotCpuAt(uint32_t slotIdx) const noexcept
        {
            return {static_cast<SIZE_T>(stagingStart + UINT64{descIncrement} * slotIdx)};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE SlotRawCpuAt(uint32_t slotIdx) const noexcept
        {
            const UINT64 base = rawTwinStart.load(std::memory_order_acquire);
            return (base != 0ull)
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(base + UINT64{descIncrement} * slotIdx)}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE ScratchCpuAt(uint32_t bit) const noexcept
        {
            return {static_cast<SIZE_T>(scratchStart + UINT64{descIncrement} * bit)};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE ScratchRawCpuAt(uint32_t bit) const noexcept
        {
            const UINT64 base = scratchRawStart.load(std::memory_order_acquire);
            return (base != 0ull)
                ? D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(base + UINT64{descIncrement} * bit)}
                : D3D12_CPU_DESCRIPTOR_HANDLE{};
        }

        ComPtr<ID3D12DescriptorHeap> stagingHeap;
        ComPtr<ID3D12DescriptorHeap> scratchHeap;
        UINT64 stagingStart = 0ull;
        UINT64 scratchStart = 0ull;
        UINT descIncrement = 0u;
        mutable std::mutex rawTwinInitMutex;
        ComPtr<ID3D12DescriptorHeap> rawTwinHeap;
        ComPtr<ID3D12DescriptorHeap> scratchRawHeap;
        std::atomic<UINT64> rawTwinStart{0ull};
        std::atomic<UINT64> scratchRawStart{0ull};
        std::atomic<uint64_t> scratchFreeMask{~0ull};
        std::atomic<uint32_t> activeSweeps{0u};
        std::atomic<uint64_t> sweepSeq{0ull};
        mutable descriptor_bridge_detail::SrwLock purgeRingLock{};
        std::atomic<uint64_t> purgeSeq{0ull};
        std::array<PurgedRecord, kPurgeRingSize> recentPurged{};
        std::array<Stripe, kStripeCount> stripes{};
        std::unique_ptr<std::atomic<uint64_t>[]> preTags;
        std::unique_ptr<uint8_t[]> setVictimToggle;
        std::unique_ptr<Entry[]> entries;
    };
#if defined(_M_X64) || defined(__x86_64__)
    static_assert(sizeof(SlotBufferAccessInfo) == 160u && alignof(SlotBufferAccessInfo) == 8u,
                  "R140 baseline layout: measure lock-held copy cost before changing SlotBufferAccessInfo");
    static_assert(sizeof(OverflowDescriptorCache::Entry) == 528u && alignof(OverflowDescriptorCache::Entry) == 8u,
                  "R140 baseline layout: 32768 entries * 528B = 16.5 MiB (5.0 MiB in bufAccess)");
#endif

    template <typename PredFn>
    static bool SweepOverflowCacheEntries(OverflowDescriptorCache* ov, PredFn&& predicate,
                                          const uint64_t* stripeMask2 = nullptr,
                                          bool bumpSweepSeq = true,
                                          bool pendingRawOnly = false) noexcept;
    OverflowDescriptorCache* EnsureOverflowDescriptorCache() const noexcept;
    bool PurgeOverflowResource(ID3D12Resource* resource, ID3D12Resource* unwrappedAlt = nullptr) const noexcept;
    UINT NotifyTitleVaResourcesCreatedImpl(std::span<const UINT64> titleVas,
        UINT64 titleSizeBytes, bool skipRegistryMutationNotify) noexcept;
    void InvalidateOverflowPendingContentIds(const std::unordered_set<uint32_t>& contentIds,
        std::span<const UINT64> titleVas, UINT64 titleSizeBytes) const noexcept;
    void ClearOverflowDescriptorCache() const noexcept;

    // Persistent CPU-only DescriptorBindingPlan cache (P01-B):
    // Caches materialized stable (non-CBV) descriptor table templates across frame
    // retirements and across per-draw CBV updates. Each plan owns a contiguous
    // CPU-only descriptor slice (and optional raw-twin slice) plus an immutable
    // TableResourceAccessSummary so CBV-only diffs and repeated tables materialize
    // in one batched CopyDescriptorsSimple + O(1) summary reuse.
    // Uses the exact same lock-striped Bloom + recentPurged linearizable protocol
    // as OverflowDescriptorCache and is purged at every resource-destroy / remap hook.
    struct DescriptorBindingPlanCache final {
        static constexpr uint32_t kSetCount = 512u;
        static constexpr uint32_t kWays = 4u;
        static constexpr uint32_t kPlanCount = kSetCount * kWays;
        static constexpr uint32_t kMaxPlanSlots = 64u;
        static constexpr uint32_t kStripeCount = 64u;
        static constexpr uint32_t kSetsPerStripe = kSetCount / kStripeCount;
        static constexpr uint32_t kScratchTables = 16u;
        static constexpr size_t kBloomWords = 8u;
        static constexpr size_t kPurgeRingSize = 64u;
        static_assert((kSetCount & (kSetCount - 1u)) == 0u);
        static_assert((kWays & (kWays - 1u)) == 0u);
        static_assert((kStripeCount & (kStripeCount - 1u)) == 0u);
        static_assert(kStripeCount == 64u);
        static_assert(kSetsPerStripe == 8u);
        static_assert((kPurgeRingSize & (kPurgeRingSize - 1u)) == 0u);

        static constexpr uint8_t kFlagValid             = 1u << 0u;
        static constexpr uint8_t kFlagHasPendingRaw     = 1u << 1u;
        static constexpr uint8_t kFlagHasDeferredUmaTex = 1u << 2u;
        static constexpr uint8_t kFlagHasRawTwin        = 1u << 3u;
        static constexpr uint8_t kFlagHasTitleVa        = 1u << 4u;
        static constexpr uint8_t kFlagHasNonZeroStride  = 1u << 5u;

        struct Stripe {
            mutable descriptor_bridge_detail::SrwLock lock{};
            std::atomic<uint32_t> activeCount{0u};
            std::atomic<uint32_t> pendingRawCount{0u};
            uint8_t pad[64u - sizeof(descriptor_bridge_detail::SrwLock) -
                        2u * sizeof(std::atomic<uint32_t>)]{};
            std::array<std::atomic<uint64_t>, kBloomWords> bloom{};
        };
        static_assert(sizeof(Stripe) == 128u);

        struct TexUavMark {
            ID3D12Resource* resource = nullptr;
            uint64_t begin = 0ull;
            uint64_t end = 0ull;
        };

        struct PlanEntry {
            uint64_t stableKeyLo = 0ull;
            uint64_t stableKeyHi = 0ull;
            uint64_t cbvSlotMask = 0ull;
            uint64_t invEpoch = 0ull;
            uint64_t recEvictEpoch = 0ull;
            uint64_t texEvictEpoch = 0ull;
            uint16_t slotCount = 0u;
            uint8_t flags = 0u;
            uint8_t rawUavDwordMask = 0u;
            std::vector<DynamicTablePool::ActiveSlotKey> stableSlotKeys;
            std::vector<uint32_t> strides;
            std::vector<uint64_t> viewAddrs;
            std::vector<ComPtr<ID3D12Resource>> retainedResources;
            std::vector<std::shared_ptr<const NativeView>> retainedViews;
            std::vector<DynamicTableLease::PublishedUavBinding> publishedUavBindings;
            std::vector<DynamicTableLease::PendingRawPublication> pendingRawPublications;
            std::vector<TexUavMark> texUavMarks;
            d3d12_internal::TableResourceAccessSummaryPtr accessSummary;
        };

        struct PurgedRecord {
            uint64_t seq = 0ull;
            uintptr_t ptr0 = 0u;
            uintptr_t ptr1 = 0u;
        };

        static constexpr uint32_t StripeForSet(uint32_t setIdx) noexcept { return setIdx >> 3u; }

        static void ComputeBloomBits(
            const ID3D12Resource* res, uint32_t& w0, uint64_t& m0, uint32_t& w1, uint64_t& m1) noexcept
        {
            OverflowDescriptorCache::ComputeBloomBits(res, w0, m0, w1, m1);
        }

        static bool MarkStripeBloomLocked(
            Stripe& stripe, const ID3D12Resource* const* ptrs, size_t count) noexcept
        {
            bool setAny = false;
            for (size_t i = 0u; i < count; ++i) {
                const ID3D12Resource* const p = ptrs[i];
                if (!p) continue;
                setAny = OverflowDescriptorCache::MarkResourceBloomBits(
                    stripe.bloom.data(), p) || setAny;
            }
            return setAny;
        }

        static bool StripeBloomMayContain(const Stripe& stripe, const ID3D12Resource* res) noexcept
        {
            return OverflowDescriptorCache::ResourceBloomMayContain(stripe.bloom.data(), res);
        }

        void RebuildStripeBloomLocked(uint32_t stripeIdx) noexcept
        {
            auto& stripe = stripes[stripeIdx];
            uint64_t bits[kBloomWords]{};
            const uint32_t firstPlan = stripeIdx * kSetsPerStripe * kWays;
            const uint32_t endPlan = firstPlan + kSetsPerStripe * kWays;
            for (uint32_t p = firstPlan; p < endPlan; ++p) {
                const auto& e = entries[p];
                if ((e.flags & kFlagValid) == 0u) continue;
                for (const auto& r : e.retainedResources) {
                    if (!r) continue;
                    uint32_t w0 = 0u, w1 = 0u;
                    uint64_t m0 = 0ull, m1 = 0ull;
                    ComputeBloomBits(r.Get(), w0, m0, w1, m1);
                    bits[w0] |= m0;
                    bits[w1] |= m1;
                }
            }
            for (size_t w = 0u; w < kBloomWords; ++w) {
                stripe.bloom[w].store(bits[w], std::memory_order_release);
            }
        }

        uint64_t RecordPurgedResource(const ID3D12Resource* p0, const ID3D12Resource* p1) noexcept
        {
            const uintptr_t u0 = reinterpret_cast<uintptr_t>(p0);
            const uintptr_t u1 = reinterpret_cast<uintptr_t>(p1);
            std::unique_lock<descriptor_bridge_detail::SrwLock> lk(purgeRingLock);
            const uint64_t nextSeq = purgeSeq.load(std::memory_order_relaxed) + 1ull;
            recentPurged[nextSeq & (kPurgeRingSize - 1u)] = PurgedRecord{nextSeq, u0, u1};
            purgeSeq.store(nextSeq, std::memory_order_seq_cst);
            return nextSeq;
        }

        bool WasAnyResourcePurgedSince(
            uint64_t snapSeq, const ID3D12Resource* const* ptrs, size_t count) const noexcept
        {
            if (count == 0u) return false;
            const uint64_t curSeq = purgeSeq.load(std::memory_order_seq_cst);
            if (curSeq == snapSeq) return false;
            if (curSeq - snapSeq >= kPurgeRingSize) return true;
            std::shared_lock<descriptor_bridge_detail::SrwLock> lk(purgeRingLock);
            const uint64_t liveSeq = purgeSeq.load(std::memory_order_acquire);
            if (liveSeq - snapSeq >= kPurgeRingSize) return true;
            for (uint64_t s = snapSeq + 1ull; s <= liveSeq; ++s) {
                const auto& rec = recentPurged[s & (kPurgeRingSize - 1u)];
                if (rec.seq != s) return true;
                for (size_t i = 0u; i < count; ++i) {
                    const uintptr_t u = reinterpret_cast<uintptr_t>(ptrs[i]);
                    if (u != 0u && (u == rec.ptr0 || u == rec.ptr1)) return true;
                }
            }
            return false;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE PlanCpuAt(uint32_t planIdx, uint32_t relSlot = 0u) const noexcept
        {
            return {static_cast<SIZE_T>(
                stagingStart + (uint64_t{planIdx} * kMaxPlanSlots + relSlot) * descIncrement)};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE PlanRawCpuAt(uint32_t planIdx, uint32_t relSlot = 0u) const noexcept
        {
            return {static_cast<SIZE_T>(
                rawTwinStart.load(std::memory_order_acquire) +
                (uint64_t{planIdx} * kMaxPlanSlots + relSlot) * descIncrement)};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE ScratchCpuAt(uint32_t scratchIdx, uint32_t relSlot = 0u) const noexcept
        {
            return {static_cast<SIZE_T>(
                scratchStart + (uint64_t{scratchIdx} * kMaxPlanSlots + relSlot) * descIncrement)};
        }

        D3D12_CPU_DESCRIPTOR_HANDLE ScratchRawCpuAt(uint32_t scratchIdx, uint32_t relSlot = 0u) const noexcept
        {
            return {static_cast<SIZE_T>(
                scratchRawStart.load(std::memory_order_acquire) +
                (uint64_t{scratchIdx} * kMaxPlanSlots + relSlot) * descIncrement)};
        }

        uint32_t AcquireScratchTable() noexcept
        {
            uint32_t mask = scratchFreeMask.load(std::memory_order_acquire);
            while (mask != 0u) {
                const uint32_t bit = static_cast<uint32_t>(std::countr_zero(mask));
                if (scratchFreeMask.compare_exchange_weak(
                        mask, mask & ~(1u << bit), std::memory_order_acq_rel, std::memory_order_acquire)) {
                    return bit;
                }
            }
            return UINT32_MAX;
        }

        void ReleaseScratchTable(uint32_t bit) noexcept
        {
            if (bit < kScratchTables) {
                scratchFreeMask.fetch_or(1u << bit, std::memory_order_release);
            }
        }

        bool EnsureRawTwinHeaps(ID3D12Device* dev) noexcept
        {
            if (rawTwinStart.load(std::memory_order_acquire) != 0ull) return true;
            if (!dev) return false;
            std::lock_guard<std::mutex> lk(rawTwinInitMutex);
            if (rawTwinStart.load(std::memory_order_acquire) != 0ull) return true;
            const D3D12_DESCRIPTOR_HEAP_DESC mainDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPlanCount * kMaxPlanSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            const D3D12_DESCRIPTOR_HEAP_DESC scratchDesc{
                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kScratchTables * kMaxPlanSlots,
                D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
            ComPtr<ID3D12DescriptorHeap> mainHeap, scrHeap;
            if (FAILED(dev->CreateDescriptorHeap(&mainDesc, IID_PPV_ARGS(mainHeap.GetAddressOf()))) || !mainHeap ||
                FAILED(dev->CreateDescriptorHeap(&scratchDesc, IID_PPV_ARGS(scrHeap.GetAddressOf()))) || !scrHeap) {
                return false;
            }
            const UINT64 mainBase = mainHeap->GetCPUDescriptorHandleForHeapStart().ptr;
            const UINT64 scrBase = scrHeap->GetCPUDescriptorHandleForHeapStart().ptr;
            if (mainBase == 0ull || scrBase == 0ull) return false;
            rawTwinHeap = std::move(mainHeap);
            scratchRawHeap = std::move(scrHeap);
            scratchRawStart.store(scrBase, std::memory_order_release);
            rawTwinStart.store(mainBase, std::memory_order_release);
            return true;
        }

        ComPtr<ID3D12DescriptorHeap> stagingHeap;
        ComPtr<ID3D12DescriptorHeap> scratchHeap;
        UINT64 stagingStart = 0ull;
        UINT64 scratchStart = 0ull;
        UINT descIncrement = 0u;
        std::mutex rawTwinInitMutex;
        ComPtr<ID3D12DescriptorHeap> rawTwinHeap;
        ComPtr<ID3D12DescriptorHeap> scratchRawHeap;
        std::atomic<UINT64> rawTwinStart{0ull};
        std::atomic<UINT64> scratchRawStart{0ull};
        std::atomic<uint32_t> scratchFreeMask{(1u << kScratchTables) - 1u};
        std::atomic<uint32_t> activeSweeps{0u};
        std::atomic<uint64_t> sweepSeq{0ull};
        mutable descriptor_bridge_detail::SrwLock purgeRingLock{};
        std::atomic<uint64_t> purgeSeq{0ull};
        std::array<PurgedRecord, kPurgeRingSize> recentPurged{};
        std::array<Stripe, kStripeCount> stripes{};
        std::unique_ptr<std::atomic<uint64_t>[]> preTags;
        std::unique_ptr<uint8_t[]> setVictimToggle;
        std::unique_ptr<PlanEntry[]> entries;
    };

    template <typename PredFn>
    static bool SweepBindingPlanEntries(DescriptorBindingPlanCache* cache, PredFn&& predicate,
                                        uint64_t stripeMask = ~0ull,
                                        bool bumpSweepSeq = true,
                                        bool pendingRawOnly = false) noexcept;
    DescriptorBindingPlanCache* EnsureBindingPlanCache() const noexcept;
    bool PurgeBindingPlanResource(ID3D12Resource* resource, ID3D12Resource* unwrappedAlt = nullptr) const noexcept;
    void InvalidateBindingPlanPendingContentIds(const std::unordered_set<uint32_t>& contentIds,
        std::span<const UINT64> titleVas, UINT64 titleSizeBytes) const noexcept;
    void ClearBindingPlanCache() const noexcept;

    bool GetOrCreateUnalignedRawBufferShadow(ID3D12Resource* srcRes,
                                             UINT64 startBytes,
                                             UINT64 spanBytes,
                                             bool allowUav,
                                             ComPtr<ID3D12Resource>& outShadow,
                                             bool poolOwned = false) const noexcept;

    bool PrepareRawBufferView(ID3D12Resource*& resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC*& desc, D3D12_SHADER_RESOURCE_VIEW_DESC& storage,
        UavShadowEntry& shadow) const noexcept;
    bool PrepareRawBufferView(ID3D12Resource*& resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC*& desc, D3D12_UNORDERED_ACCESS_VIEW_DESC& storage,
        UavShadowEntry& shadow) const noexcept;

    // S_FALSE leaves ordinary views to their existing path. S_OK returns a
    // complete native descriptor, including raw alignment and shadow metadata.
    HRESULT PrepareProjectedSrv(const ScarlettResource::NativeBufferBinding& binding,
        const D3D12_SHADER_RESOURCE_VIEW_DESC* rawDesc, PendingRawMaterializeResult& result) const noexcept;
    HRESULT PrepareProjectedUav(const ScarlettResource::NativeBufferBinding& binding,
        const ScarlettResource::NativeBufferBinding& counterBinding,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* rawDesc, PendingRawMaterializeResult& result) const noexcept;
    HRESULT InspectLazyProjectedUav(const MirrorViewRecord& record,
        const ScarlettResource::NativeBufferBinding& binding, PendingRawMaterializeResult& result) const noexcept;

    bool IsCpuMirrorTokenLive(const CpuMirrorToken& tok) const noexcept;

    static uint64_t HashPendingRawBytes(bool isUav, const void* resBytes, uint8_t resLen,
                                        const void* viewBytes, uint8_t viewLen) noexcept;

    static CpuMirrorToken BuildPendingRawMirrorToken(uint64_t heapId, UINT slotIndex, uint64_t seq,
                                                     bool isUav, uint64_t contentHash) noexcept;

    uint32_t AllocatePendingRawLocalSeq() const noexcept;

    Heap* FindHeapByLowIdLocked(uint32_t heapIdLow) const noexcept;

    Heap* FindHeapByIdLocked(uint64_t heapId) const noexcept;

    void ClearPendingRawSlot(Heap& heap, UINT index) const noexcept;

    void ClearPendingRawRange(Heap& heap, UINT index, UINT count) const noexcept;

    bool InternTokenFromPendingResult(const PendingRawMaterializeResult& res,
                                      CpuMirrorToken& outToken,
                                      SrvMirrorTokenUsage usage = SrvMirrorTokenUsage::PendingRawCache) const noexcept;

    // Caller holds the view stripe; pending sequence and active guard epoch must still
    // identify the native publication before retiring its dirty bit.
    void FinishPendingRawNativeSlotLocked(Heap& heap, UINT slot, uint64_t expectedSeq,
                                          uint64_t expectedGuardEpoch,
                                          uint16_t guardVaShard = kPendingRawVaShardTopology,
                                          const CpuMirrorToken* materializedToken = nullptr,
                                          const PendingRawEpochStamp* stamp = nullptr) const noexcept;

    // The view stripe protects all native publication and write-memo invalidation.
    static void UpdateSlotShadowLocked(Heap& heap, UINT slot, UavShadowEntry shadow,
                                       UavShadowEntry rawTwinShadow = {}) noexcept;
    static void AttachRawTwinShadowLocked(Heap& heap, UINT slot, UavShadowEntry rawTwinShadow) noexcept;
    static void PublishPendingMirrorSigLocked(Heap& heap, UINT slot, uint64_t sig,
                                               bool committed) noexcept;
    static void QueuePublishedDeferredPlaceholderLocked(Heap& heap, UINT slot, uint64_t sig) noexcept;
    void WriteDeferredSrvToSlotLocked(Heap& heap, UINT slot, ID3D12Resource* resource,
                                       const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) const noexcept;
    std::shared_ptr<const NativeView> InstallResolvedSlotViewLocked(
        Heap& heap, UINT slot, ID3D12Resource* resource, ID3D12Resource* counter,
        bool unordered, const D3D12_SHADER_RESOURCE_VIEW_DESC* srv = nullptr,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* uav = nullptr,
        CbvSnapshotPtr cbvSnapshot = {},
        UINT64 cbvTitleAddr = 0ull,
        UINT cbvTitleSize = 0u,
        uint64_t cbvContentHash = 0ull,
        const UavShadowEntry* shadow = nullptr, BufferViewProjection projection = {},
        const UmaBackingSpan& umaBacking = {}) const noexcept;

    void CommitPendingResultToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                         const PendingRawMaterializeResult& res,
                                         const CpuMirrorToken& realTok,
                                         uint64_t expectedGuardEpoch,
                                         bool allowDeferredTexCreate = true,
                                         bool* outAttemptedDeferredCreate = nullptr,
                                         uint16_t guardVaShard = kPendingRawVaShardTopology) const noexcept;

    static bool ReadCpuMirrorSlotToken(const Heap& heap, UINT slot, CpuMirrorToken& token) noexcept;
    static bool WriteCpuMirrorSlotToken(const Heap& heap, UINT slot, const CpuMirrorToken& token) noexcept;
    static bool ReadCpuMirrorTokenRange(const Heap& heap, UINT first, UINT count,
                                        CpuMirrorToken* tokens) noexcept;
    static bool ReadPendingRawSlotSignature(const Heap& heap, UINT slot, uint64_t expectedSeq,
                                            uint64_t& signature, bool* replaced = nullptr) noexcept;

    enum class CachedCommitStatus : uint8_t {
        Committed = 0u,
        AlreadyRetiredOrReplaced = 1u,
        EpochChanged = 2u,
        TokenStaleOrEvicted = 3u,
        Failed = 4u,
    };

    bool CommitCachedMirrorTokenToNativeSlot(Heap& heap, UINT slot, uint64_t expectedSeq,
                                             const CpuMirrorToken& realTok,
                                             uint64_t expectedGuardEpoch,
                                             bool allowDeferredTexCreate = true,
                                             bool* outAttemptedDeferredCreate = nullptr,
                                             uint16_t guardVaShard = kPendingRawVaShardTopology,
                                             CachedCommitStatus* outStatus = nullptr) const noexcept;


    UINT DrainDeferredTexPendingLocked(Heap& heap,
                                       UINT maxCreates,
                                       LONGLONG qpcBudgetTicks,
                                       UINT* outSynced = nullptr,
                                       UINT64 maxBakeBackingBytes = 0ull) const noexcept;

    UINT PromoteReadableNoAccessDeferredTexLocked(Heap& heap,
                                                  UINT maxPromotes,
                                                  LONGLONG qpcBudgetTicks,
                                                  bool* outCompleted = nullptr) const noexcept;

    bool MaterializePendingRawSlotLocked(Heap& heap, UINT slotIndex, bool commitNativeSlot,
                                         CpuMirrorToken* outRealToken,
                                         PendingRawMaterializeResult* outResult,
                                         bool allowDeferredTexCreate = true,
                                         bool* outAttemptedDeferredCreate = nullptr,
                                         uint64_t expectedSourceSeq = 0ull,
                                         bool* outVisited = nullptr,
                                         bool tryClaimOnly = false,
                                         bool* outWasContended = nullptr) const noexcept;

    UINT MaterializePendingRawRangeLocked(Heap& heap, UINT index, UINT count,
                                          bool allowDeferredTexCreate = true,
                                          LONGLONG qpcBudgetTicks = 0LL,
                                          UINT maxDeferredCreates = UINT_MAX) const noexcept;

    bool ResolvePendingRawToken(const CpuMirrorToken& tok,
                                bool allowMaterialize,
                                CpuMirrorToken& outRealToken,
                                PendingRawMaterializeResult* outResult,
                                std::shared_ptr<const MirrorViewRecord>* outRecord = nullptr,
                                PendingRawEpochStamp* outStamp = nullptr,
                                bool allowReviveOrigin = true) const noexcept;
    void TryReviveEvictedDirectOriginSlot(
        const CpuMirrorToken& pendingTok, const CpuMirrorToken& resolvedTok) const noexcept;
    std::shared_ptr<const MirrorViewRecord> LookupCpuMirrorViewRecord(const CpuMirrorToken& tok) const noexcept;
    BufferSrvInspectStatus InspectResolvedBufferSrvRecord(
        const std::shared_ptr<const MirrorViewRecord>& record,
        D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
        ComPtr<ID3D12Resource>& resource,
        std::weak_ptr<const void>* outCacheLifetime = nullptr,
        BufferProjectionRange* outProjection = nullptr) const noexcept;

    std::mutex nullHeapMutex_;
    std::unordered_map<UINT, std::array<ComPtr<ID3D12DescriptorHeap>, 2>> nullHeaps_;
    std::unordered_map<UINT, ComPtr<ID3D12DescriptorHeap>> nullRawHeaps_;
    std::atomic<UINT> translatedViewHeapLimit_{0u};
    std::atomic<UINT> translatedRawViewsBase_{0u};
    ComPtr<ID3D12Device> device_;
    // Heaps and queues may keep the bridge alive after the wrapper device is released.
    const std::shared_ptr<const ScarlettResourceAddressRegistry> resourceRegistry_;
    ComPtr<ID3D12Resource> lazyUavTagBuffer_;
    std::atomic<ID3D12Resource*> lazyUavTagBufferPtr_{nullptr};
    std::atomic<UINT64> lazyUavTagMaxSlots_{0ull};
    std::atomic<uint64_t> nextLazyUavTagSlot_{1ull};
    mutable std::mutex lazyUavTagMutex_;
    // Bit 63 tags globally unique monotonic SRV/UAV NativeView keys so
    // CopyViewMetadata can prove exact shared_ptr identity lock-free without
    // colliding with 48-bit CBV GPU virtual addresses or 0/1 sentinels.
    static constexpr uint64_t kUniqueNativeViewKeyBit = uint64_t{1} << 63u;
    static inline std::atomic<uint64_t> nextNativeViewKey_{kUniqueNativeViewKeyBit | 2ull};
    static inline std::atomic<uint64_t> nextHeapId_{1ull};
    mutable descriptor_bridge_detail::StripedSharedMutex mutex_;
    std::vector<Heap*> heaps_;
    std::array<std::vector<Heap*>, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> heapsByType_;
    void InitializeFrameTableRetention() noexcept;
    void ConfigureFrameTablePool(DynamicTablePool& pool) const noexcept;
    static void DetachFrameTablePool(DynamicTablePool& pool) noexcept;
    std::shared_ptr<RetainedFrameTables> retainedFrameTables_;
    std::atomic<bool> cpuCopyMirrorEnabled_{false};
    mutable std::mutex cpuMirrorStoreInitMutex_;
    std::unique_ptr<CpuMirrorRecordStore> cpuMirrorStore_;
    std::atomic<CpuMirrorRecordStore*> cpuMirrorStorePtr_{nullptr};
    mutable descriptor_bridge_detail::SrwLock cbvRestageLock_;
    std::atomic<CbvRestageFn> cbvRestageFn_{nullptr};
    void* cbvRestageCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock deferredTexMatLock_;
    std::atomic<DeferredUmaTexMaterializeFn> deferredTexMatFn_{nullptr};
    void* deferredTexMatCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock pendingRawMatLock_;
    std::atomic<PendingRawMaterializeFn> pendingRawMatFn_{nullptr};
    void* pendingRawMatCtx_ = nullptr;
    mutable descriptor_bridge_detail::SrwLock bindlessBufFilterLock_;
    std::atomic<BindlessBufferUmaFilterFn> bindlessBufFilterFn_{nullptr};
    void* bindlessBufFilterCtx_ = nullptr;
    uint8_t pendingRawSeqPad0_[56]{};
    mutable std::atomic<uint64_t> nextPendingRawSeq_{1ull};
    uint8_t pendingRawSeqPad1_[56]{};
    mutable std::atomic<uint64_t> shaderVisiblePendingRawDirtyCount_{0ull};
    uint8_t pendingRawSeqPad2_[56]{};
    mutable std::atomic<uint64_t> shaderVisibleVaRebindDirtyCount_{0ull};
    mutable std::atomic<uint64_t> shaderVisibleDirectDirtyCount_{0ull};
    mutable std::atomic<int64_t> shaderVisibleLazyCount_{0};
    mutable std::atomic<uint64_t> shaderVisibleDeferredTexPendingCount_{0ull};
    mutable std::atomic<uint64_t> shaderVisibleDeferredTexNoAccessCount_{0ull};
    uint8_t pendingRawSeqPad4_[56]{};
    mutable std::atomic<int64_t> totalUavShadowCount_{0};
    uint8_t pendingRawSeqPad5_[56]{};
    mutable std::atomic<uint64_t> rawTwinShadowEpoch_{1ull};
    mutable PendingRawHistoryStore pendingRawHistory_{};
    mutable std::atomic<uint64_t> vaTopologyEpoch_{1ull};
    mutable std::atomic<uint64_t> vaInvalidationEpoch_{1ull};
    mutable std::atomic<uint64_t> vaGlobalClearEpoch_{1ull};
    // 256-shard 1-MiB-page-partitioned VA invalidation epochs and exact VA coverage
    // for active PendingRaw decodes (sorted non-overlapping [start, end) intervals
    // per shard + 256-bit physical-alias forwarding mask + 16,384-slot point-VA memo).
    // A registry VA mutation bumps ONLY overlapping shard(s) and their alias-linked
    // raw shards, leaving all unrelated PendingRaw caches intact. Strict leaf locks.
    struct PendingRawVaShard {
        mutable descriptor_bridge_detail::SrwLock lock{};
        std::atomic<uint64_t> invEpoch{1ull};
        std::atomic<uint64_t> activeEpoch{0ull};
        std::map<UINT64, UINT64> spans{};
        std::array<uint64_t, 4u> aliasTargetShards{};
        uint64_t spansEpoch = 1ull;
        bool overflowed = false;
    };
    mutable std::array<PendingRawVaShard, kPendingRawVaShardCount> pendingRawVaShards_{};
    mutable std::unique_ptr<std::atomic<uint64_t>[]> pendingRawVaPointMemo_;

    // Lock-free 64 KiB per-slot hint bitmap (524,288 exact slots, covering the workload's
    // ~369k direct-visible slots with zero wraparound collisions) + 1 KiB L0 summary
    // bitmap tracking direct-visible buffer SRV/UAV slots stamped with
    // ComputeEvictedTokenSig. Lets ResolvePendingRawToken skip non-evicted slots in
    // 1 atomic load (~1 ns) and lets submission sync revive evicted direct-
    // bindless buffer descriptors in O(evicted) once slab churn settles.
    static constexpr uint32_t kEvictedDirectBufHintSlots = 524288u;
    static constexpr uint32_t kEvictedDirectBufHintWords = kEvictedDirectBufHintSlots / 64u;
    static constexpr uint32_t kEvictedDirectBufHintL0Words = kEvictedDirectBufHintWords / 64u;
    static_assert((kEvictedDirectBufHintSlots & (kEvictedDirectBufHintSlots - 1u)) == 0u);
    static_assert((kEvictedDirectBufHintWords % 64u) == 0u);
    // Background revival bitmap (dynamic-slab detaches ONLY; cold-rotated static
    // slabs intentionally omit this bitmap so dead off-screen slots are never pumped back).
    mutable std::array<std::atomic<uint64_t>, kEvictedDirectBufHintWords> evictedDirectBufHintBits_{};
    mutable std::array<std::atomic<uint64_t>, kEvictedDirectBufHintL0Words> evictedDirectBufHintL0Bits_{};
    // Exact O(1) demand-revival filter for TryReviveEvictedDirectOriginSlot (set for BOTH
    // dynamic-slab detaches and cold-rotated static slabs so actively-drawn copied=1 meshes
    // auto-revive their origin direct-bindless slot on their very next draw).
    mutable std::array<std::atomic<uint64_t>, kEvictedDirectBufHintWords> evictedDirectOriginBits_{};
    mutable std::atomic<int64_t> evictedDirectBufHintSetCount_{0};
    mutable std::atomic<uint32_t> evictedDirectBufReviveCursor_{0u};
    mutable std::atomic<uint64_t> evictedDirectBufReviveLastDynDet_{0ull};
    mutable std::atomic<uint64_t> evictedDirectBufReviveCooldownUntilMs_{0ull};

    void SetEvictedDirectOriginSlotHint(UINT slot) const noexcept
    {
        const uint32_t idx = slot & (kEvictedDirectBufHintSlots - 1u);
        evictedDirectOriginBits_[idx >> 6u].fetch_or(
            uint64_t{1} << (idx & 63u), std::memory_order_release);
    }

    bool HasEvictedDirectOriginSlotHint(UINT slot) const noexcept
    {
        const uint32_t idx = slot & (kEvictedDirectBufHintSlots - 1u);
        return (evictedDirectOriginBits_[idx >> 6u].load(std::memory_order_acquire) &
                (uint64_t{1} << (idx & 63u))) != 0ull;
    }

    void ClearEvictedDirectOriginSlotHint(UINT slot) const noexcept
    {
        const uint32_t idx = slot & (kEvictedDirectBufHintSlots - 1u);
        evictedDirectOriginBits_[idx >> 6u].fetch_and(
            ~(uint64_t{1} << (idx & 63u)), std::memory_order_acq_rel);
    }

    void SetEvictedDirectBufSlotHint(UINT slot) const noexcept
    {
        SetEvictedDirectOriginSlotHint(slot);
        const uint32_t idx = slot & (kEvictedDirectBufHintSlots - 1u);
        const uint32_t word = idx >> 6u;
        const uint64_t bit = uint64_t{1} << (idx & 63u);
        const uint64_t prev = evictedDirectBufHintBits_[word].fetch_or(bit, std::memory_order_seq_cst);
        evictedDirectBufHintL0Bits_[word >> 6u].fetch_or(
            uint64_t{1} << (word & 63u), std::memory_order_seq_cst);
        if ((prev & bit) == 0ull) {
            evictedDirectBufHintSetCount_.fetch_add(1, std::memory_order_release);
        }
    }

    bool HasAnyEvictedDirectBufSlotHint() const noexcept
    {
        return evictedDirectBufHintSetCount_.load(std::memory_order_acquire) > 0;
    }

    void ClearEvictedDirectBufSlotHint(UINT slot) const noexcept
    {
        ClearEvictedDirectOriginSlotHint(slot);
        const uint32_t idx = slot & (kEvictedDirectBufHintSlots - 1u);
        const uint32_t word = idx >> 6u;
        const uint64_t bit = uint64_t{1} << (idx & 63u);
        const uint64_t prev = evictedDirectBufHintBits_[word].fetch_and(~bit, std::memory_order_acq_rel);
        if ((prev & bit) != 0ull) {
            evictedDirectBufHintSetCount_.fetch_sub(1, std::memory_order_release);
        }
    }

    static UINT64 ExtractPendingRawTitleVa(const void* viewBytes, uint8_t viewLen) noexcept
    {
        constexpr size_t kTitleVaOffset = 0x28u;
        if (!viewBytes || viewLen < kTitleVaOffset + sizeof(UINT64)) {
            return 0ull;
        }
        UINT64 va = 0ull;
        std::memcpy(&va, static_cast<const uint8_t*>(viewBytes) + kTitleVaOffset, sizeof(va));
        return va;
    }

    static constexpr size_t PendingRawVaShardIndex(UINT64 va) noexcept
    {
        return static_cast<size_t>(va >> kPendingRawVaPageShift) & (kPendingRawVaShardCount - 1u);
    }

    static uint16_t PendingRawVaShardTagForVa(UINT64 va) noexcept
    {
        return (va != 0ull)
            ? static_cast<uint16_t>(PendingRawVaShardIndex(va))
            : kPendingRawVaShardZeroVa;
    }

    static uint64_t CurrentNullRetryBucket64() noexcept
    {
        return static_cast<uint64_t>(::GetTickCount64() >> 8u);
    }

    static uint8_t CurrentNullRetryBucket8() noexcept
    {
        return static_cast<uint8_t>(CurrentNullRetryBucket64() & 0xFFull);
    }

    uint64_t ReadPendingRawVaEpoch(uint16_t shardTag) const noexcept
    {
        if (shardTag < kPendingRawVaShardCount) {
            const uint64_t g = vaGlobalClearEpoch_.load(std::memory_order_acquire);
            const uint64_t s = pendingRawVaShards_[shardTag].invEpoch.load(std::memory_order_acquire);
            return (g << 32u) | (s & 0xFFFFFFFFull);
        }
        if (shardTag == kPendingRawVaShardZeroVa) {
            return vaGlobalClearEpoch_.load(std::memory_order_acquire) << 32u;
        }
        if (shardTag == kPendingRawVaShardTopology) {
            return vaTopologyEpoch_.load(std::memory_order_acquire);
        }
        return vaInvalidationEpoch_.load(std::memory_order_acquire);
    }

    bool IsPendingRawGuardCurrent(uint16_t guardShard, uint64_t expectedEpoch) const noexcept
    {
        return expectedEpoch != 0ull && ReadPendingRawVaEpoch(guardShard) == expectedEpoch;
    }

    bool IsPendingRawSlotEpochCurrent(const Heap::PendingRawSlot& slot) const noexcept
    {
        const uint64_t ep = slot.MaterializedEpoch();
        if (ep == 0ull) {
            return false;
        }
        switch (slot.vaEpochMode) {
        case kPendingRawEpochModeShardOk:
            return ReadPendingRawVaEpoch(static_cast<uint16_t>(slot.vaShard)) == ep;
        case kPendingRawEpochModeShardNull:
            return ReadPendingRawVaEpoch(static_cast<uint16_t>(slot.vaShard)) == ep &&
                   CurrentNullRetryBucket8() == slot.nullRetryBucket;
        case kPendingRawEpochModeZeroVa:
            return ReadPendingRawVaEpoch(kPendingRawVaShardZeroVa) == ep;
        case kPendingRawEpochModeGlobalInv:
            return vaInvalidationEpoch_.load(std::memory_order_acquire) == ep;
        default:
            return vaTopologyEpoch_.load(std::memory_order_acquire) == ep;
        }
    }

    PendingRawEpochStamp BuildPendingRawEpochStamp(
        UINT64 titleVa, bool decodeOk, const CpuMirrorToken& token,
        uint64_t decodeVaEpoch, uint64_t decodeTopologyEpoch) const noexcept
    {
        PendingRawEpochStamp stamp{};
        const bool okWithToken = decodeOk &&
            (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire) ||
             token.magic == kCpuMirrorTokenMagic);
        if (titleVa == 0ull) {
            stamp.guardShard = kPendingRawVaShardZeroVa;
            stamp.epoch = decodeVaEpoch;
            stamp.epochMode = kPendingRawEpochModeZeroVa;
            return stamp;
        }
        const uint8_t shardIdx = static_cast<uint8_t>(PendingRawVaShardIndex(titleVa));
        stamp.guardShard = static_cast<uint16_t>(shardIdx);
        stamp.vaShard = shardIdx;
        stamp.epoch = decodeVaEpoch;
        if (okWithToken) {
            stamp.epochMode = kPendingRawEpochModeShardOk;
        } else if (!decodeOk) {
            stamp.epochMode = kPendingRawEpochModeShardNull;
            stamp.nullRetryBucket = CurrentNullRetryBucket8();
        } else {
            stamp.guardShard = kPendingRawVaShardTopology;
            stamp.epoch = decodeTopologyEpoch;
            stamp.epochMode = kPendingRawEpochModeTopology;
        }
        return stamp;
    }

    void BumpPendingRawInvalidationEpoch() const noexcept;
    void TrackPendingRawVaAddress(UINT64 va, uint16_t ownerShard, uint64_t expectedOwnerEpoch) const noexcept;
    UINT64 TrackConcretePendingRawVa(const PendingRawWriteRequest& request,
                                     uint16_t ownerShard, uint64_t expectedOwnerEpoch) const noexcept;

    friend struct DescriptorBridgeTestAccess;

    // Shared 1x1 neutral gray (0x80,0x80,0x80,0xFF) placeholder textures (or
    // magenta when PC_COMPAT_D3D12_NULL_MAGENTA=1) for in-flight deferred UMA
    // textures so non-bake draws never sample solid black (0,0,0,0). Returns
    // nullptr for integer SRV formats so NULL descriptors preserve return type.
    ID3D12Resource* ResolveNeutralDeferredTexResource(
        D3D12_SRV_DIMENSION dim,
        DXGI_FORMAT srvFmt = DXGI_FORMAT_R8G8B8A8_UNORM) const noexcept;
    mutable std::mutex neutralTexMutex_;
    mutable std::atomic<bool> neutralTexInit_{false};
    mutable std::unique_ptr<descriptor_bridge_detail::NeutralTextureUpload> neutralTexUpload_;
    mutable ComPtr<ID3D12Resource> neutralTex1D_;
    mutable ComPtr<ID3D12Resource> neutralTex2D_;
    mutable ComPtr<ID3D12Resource> neutralTex2DArray6_;
    mutable ComPtr<ID3D12Resource> neutralTex3D_;
    mutable ComPtr<ID3D12Resource> neutralTex1DSrgb_;
    mutable ComPtr<ID3D12Resource> neutralTex2DSrgb_;
    mutable ComPtr<ID3D12Resource> neutralTex2DArray6Srgb_;
    mutable ComPtr<ID3D12Resource> neutralTex3DSrgb_;
    mutable std::atomic<uint64_t> deferredTexEvictEpoch_{1ull};
    mutable std::atomic<uint64_t> directMirrorCacheEpoch_{1ull};
    mutable std::atomic<uint64_t> cpuMirrorRecordEvictionEpoch_{1ull};
    mutable std::atomic<uint64_t> pendingRawCacheEvictionEpoch_{1ull};
    mutable SamplerMirrorStore samplerMirrorStore_{};
    mutable std::mutex samplerSyncMutex_;
    mutable UnalignedRawBufferShadowPool unalignedRawShadows_{};
    mutable std::mutex overflowDescriptorCacheMutex_;
    mutable std::unique_ptr<OverflowDescriptorCache> overflowDescriptorCache_;
    mutable std::atomic<OverflowDescriptorCache*> overflowDescriptorCachePtr_{nullptr};
    mutable std::mutex bindingPlanCacheMutex_;
    mutable std::unique_ptr<DescriptorBindingPlanCache> bindingPlanCache_;
    mutable std::atomic<DescriptorBindingPlanCache*> bindingPlanCachePtr_{nullptr};
    std::shared_ptr<void> shadowTwinLifeGuard_{};
    mutable CpuMirrorStatCounters cpuMirrorStats_{};
    mutable std::array<NativeViewResIndexShard, kNativeViewResIndexShards> nativeViewResIndex_{};
    mutable std::atomic<uint64_t> nativeViewResIndexTotal_{0ull};

    // Index each span once. Its size class bounds how far back an overlap lookup must start.
    static constexpr size_t kUmaBackingSizeClasses = 64u;
    struct NativeViewUmaBackingIndex {
        mutable descriptor_bridge_detail::SrwLock lock;
        std::map<std::pair<UINT64, UINT64>, NativeViewSlotSet> ranges;
        std::atomic<uint64_t> count{0ull};
    };
    static size_t UmaBackingSizeClass(const UmaBackingSpan& span) noexcept
    {
        return static_cast<size_t>(std::bit_width(span.end - span.begin - 1ull));
    }
    mutable std::array<NativeViewUmaBackingIndex, kUmaBackingSizeClasses + 1u> nativeViewUmaBackingIndex_{};

    struct DeferredVaSlotRef {
        uint64_t heapId = 0ull;
        UINT slot = 0u;
        uint64_t pendingSeq = 0ull;
        uint64_t tokenSig = 0ull;
        bool operator==(const DeferredVaSlotRef&) const noexcept = default;
    };
    struct DeferredVaSlotRefHash {
        size_t operator()(const DeferredVaSlotRef& ref) const noexcept
        {
            size_t hash = std::hash<uint64_t>{}(ref.heapId);
            const auto mix = [&hash](uint64_t value) noexcept {
                hash ^= std::hash<uint64_t>{}(value) + 0x9e3779b97f4a7c15ull +
                        (hash << 6u) + (hash >> 2u);
            };
            mix(ref.slot);
            mix(ref.pendingSeq);
            mix(ref.tokenSig);
            return hash;
        }
    };
    static constexpr size_t kDeferredVaShardCount = 64u;
    static constexpr UINT64 kDeferredVaPageShift = 16u;
    static constexpr size_t DeferredVaShardIndex(UINT64 va) noexcept
    {
        return static_cast<size_t>((va >> kDeferredVaPageShift) & (kDeferredVaShardCount - 1u));
    }
    struct DeferredVaShard {
        mutable descriptor_bridge_detail::SrwLock lock{};
        std::map<UINT64, std::unordered_set<DeferredVaSlotRef, DeferredVaSlotRefHash>> index;
    };
    mutable std::array<DeferredVaShard, kDeferredVaShardCount> deferredVaShards_{};
    mutable std::atomic<uint64_t> deferredVaSlotCount_{0ull};

    struct DirectCbvQueueFence {
        ComPtr<ID3D12Fence> fence;
        UINT64 value = 0ull;
    };
    mutable std::mutex directCbvRetireMutex_;
    // If a submitted fence could not be tracked, do not recycle CBV generations.
    mutable bool directCbvFenceTrackingFailed_ = false; // guarded by directCbvRetireMutex_
    mutable std::vector<DirectCbvQueueFence> directCbvLatestFences_;
    mutable std::vector<DirectCbvQueueFence> directCbvDrainingFences_;
    mutable std::atomic<uint32_t> directCbvActiveGen_{0u};
    mutable std::atomic<bool> directCbvHasDrainingGen_{false};

    bool IsBindlessUmaBufferCandidate(ID3D12Resource* res) const noexcept;

    static void RegisterVisibleViewHeap(
        ID3D12DescriptorHeap* nativeVisibleHeap,
        const ScarlettDescriptorBridge* bridge,
        const Heap* heap) noexcept;
    static void UnregisterVisibleViewHeap(ID3D12DescriptorHeap* nativeVisibleHeap) noexcept;
    static void UnregisterVisibleViewHeapsForBridge(const ScarlettDescriptorBridge* bridge) noexcept;

    // Borrow the thread's observation only for the calling leaf operation.
    const std::shared_ptr<const BindlessDirectBufferState>& FindBindlessDirectBufferState(
        ID3D12DescriptorHeap* visibleHeap) const noexcept;

    void RetireCompletedDirectCbvBoundsLocked(bool allowFlip) const noexcept;
};

} // namespace pc_compat

#include "descriptors/descriptor_slot_trace.inl"
#include "descriptors/descriptor_slot_pool.inl"
