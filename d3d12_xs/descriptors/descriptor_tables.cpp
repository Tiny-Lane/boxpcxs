#include "../scarlett_descriptor_bridge.h"
#include "descriptor_xmem_sec_epoch.h"
#include "../scarlett_resource_registry.h"
#include "../memory/scarlett_physical_budget.h"
#include "../memory/scarlett_mapped_identity.h"
#include "../memory/scarlett_write_watch_journal.h"
#include "../scarlett_srv_backing.h"
#include "../srv_backing/srv_backing_layout.h"
#include "../srv_backing/srv_backing_xcrdapi_notify.h"
#include "../../common/phase_profile_clock.h"
#include "../../common/telemetry_file.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

namespace pc_compat {
namespace {

template <typename T, UINT Capacity>
struct InPlaceSlotArray {
    // Each slot is an independent union element inside a true C++ array Slot[Capacity],
    // avoiding both std::launder on empty storage and pointer arithmetic across
    // individually placement-new'd objects.
    union Slot {
        std::byte empty;
        T value;
        Slot() noexcept {}
        ~Slot() noexcept {}
    };
    Slot slots_[Capacity];
    UINT count_ = 0u;

    InPlaceSlotArray() noexcept = default;
    InPlaceSlotArray(const InPlaceSlotArray&) = delete;
    InPlaceSlotArray& operator=(const InPlaceSlotArray&) = delete;
    ~InPlaceSlotArray() noexcept { clear(); }

    T& operator[](UINT i) noexcept { return slots_[i].value; }
    const T& operator[](UINT i) const noexcept { return slots_[i].value; }
    UINT size() const noexcept { return count_; }
    static constexpr UINT capacity() noexcept { return Capacity; }

    template <typename... Args>
    T& emplace_back(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
    {
        T* slot = std::construct_at(&slots_[count_].value, std::forward<Args>(args)...);
        ++count_;
        return *slot;
    }

    void clear() noexcept
    {
        for (UINT i = count_; i > 0u; --i) {
            std::destroy_at(&slots_[i - 1u].value);
        }
        count_ = 0u;
    }
};

using descriptor_xmem_detail::MirrorXMemSectionRangeEpoch;
using descriptor_xmem_detail::QueryMirrorXMemSectionRangeEpoch;
using descriptor_xmem_detail::IsMirrorXMemSectionRangeUnchanged;
using descriptor_xmem_detail::IsRoBlockInlineSecEpochUnchanged;
using descriptor_xmem_detail::StoreRoBlockInlineSecEpoch;

inline UINT64 ComputeBufferElementByteStride(
    DXGI_FORMAT format, UINT structuredStride, bool isRaw) noexcept
{
    if (structuredStride != 0u) return static_cast<UINT64>(structuredStride);
    if (isRaw || format == DXGI_FORMAT_R32_TYPELESS) return 4ull;
    const UINT typed = srv_backing::TypedBufferElementBytes(format);
    return (typed != 0u) ? static_cast<UINT64>(typed) : 4ull;
}

inline void ComputeBufferViewByteSpanFromElemBytes(
    UINT64 elemBytes, UINT64 firstElement, UINT numElements,
    UINT64& outOffset, UINT64& outLength, uint32_t& outStride) noexcept
{
    outStride = (elemBytes <= UINT32_MAX) ? static_cast<uint32_t>(elemBytes) : 0u;
    if (elemBytes == 0ull || firstElement > UINT64_MAX / elemBytes) {
        outOffset = 0ull;
        outLength = 0ull;
        return;
    }
    outOffset = firstElement * elemBytes;
    if (numElements == 0u || static_cast<UINT64>(numElements) > UINT64_MAX / elemBytes) {
        outLength = 0ull;
        return;
    }
    outLength = static_cast<UINT64>(numElements) * elemBytes;
}

inline void ComputeBufferViewByteSpan(
    UINT64 firstElement, UINT numElements, DXGI_FORMAT format, UINT structuredStride, bool isRaw,
    UINT64& outOffset, UINT64& outLength, uint32_t& outStride, UINT64* outElemBytes = nullptr) noexcept
{
    const UINT64 elemBytes = ComputeBufferElementByteStride(format, structuredStride, isRaw);
    if (outElemBytes) *outElemBytes = elemBytes;
    ComputeBufferViewByteSpanFromElemBytes(
        elemBytes, firstElement, numElements, outOffset, outLength, outStride);
}

class MirrorRoSectionEpochCache final {
public:
    static MirrorRoSectionEpochCache& Instance() noexcept
    {
        static MirrorRoSectionEpochCache s_inst;
        return s_inst;
    }

    bool TryCheckUnchanged(uint64_t heapId, uint64_t basePage, uint64_t endPageExcl) noexcept
    {
        MirrorXMemSectionRangeEpoch tok{};
        {
            std::lock_guard lock(mutex_);
            for (const auto& e : entries_) {
                if (e.valid && e.heapId == heapId &&
                    e.basePage == basePage && e.endPageExcl == endPageExcl) {
                    tok = e.token;
                    break;
                }
            }
        }
        if (tok.sectionSlotId == 0u) return false;
        return IsMirrorXMemSectionRangeUnchanged(tok);
    }

    void Store(uint64_t heapId, uint64_t basePage, uint64_t endPageExcl,
               const MirrorXMemSectionRangeEpoch& tok) noexcept
    {
        std::lock_guard lock(mutex_);
        size_t target = entries_.size();
        for (size_t i = 0u; i < entries_.size(); ++i) {
            if (entries_[i].valid && entries_[i].heapId == heapId) {
                target = i;
                break;
            }
            if (!entries_[i].valid && target == entries_.size()) {
                target = i;
            }
        }
        if (target == entries_.size()) {
            target = nextVictim_++ & (entries_.size() - 1u);
        }
        entries_[target] = Entry{heapId, basePage, endPageExcl, tok, true};
    }

    void Invalidate(uint64_t heapId) noexcept
    {
        std::lock_guard lock(mutex_);
        for (auto& e : entries_) {
            if (e.valid && e.heapId == heapId) {
                e.valid = false;
            }
        }
    }

private:
    struct Entry {
        uint64_t heapId = 0ull;
        uint64_t basePage = 0ull;
        uint64_t endPageExcl = 0ull;
        MirrorXMemSectionRangeEpoch token{};
        bool valid = false;
    };

    std::mutex mutex_;
    std::array<Entry, 8u> entries_{};
    size_t nextVictim_ = 0u;
};

// Inline lock-free section-range epoch helpers are imported from descriptor_xmem_sec_epoch.h.

template <typename Visit>
bool VisitResetDescriptorPages(
    ScarlettDescriptorBridge::QueryWriteWatchFn queryFn, uintptr_t heapBase,
    SIZE_T directBytes, UINT stride, UINT slots, Visit&& visit) noexcept
{
    constexpr SIZE_T kPageBytes = 4096u;
    if (directBytes == 0u || directBytes > UINTPTR_MAX - heapBase) return false;
    const uintptr_t heapEnd = heapBase + directBytes;
    const uintptr_t firstPage = heapBase & ~(uintptr_t{kPageBytes} - 1u);
    // A single reset with capacity for every page cannot drop a truncated
    // result or confuse continuous writes with the tail of an old batch.
    const ULONG_PTR capacity = (heapEnd - 1u - firstPage) / kPageBytes + 1u;
    std::array<PVOID, 1024u> inlinePages{};
    std::unique_ptr<PVOID[]> large;
    PVOID* pages = inlinePages.data();
    if (capacity > inlinePages.size()) {
        try {
            large = std::make_unique<PVOID[]>(capacity);
        } catch (const std::bad_alloc&) {
            return false;
        }
        pages = large.get();
    }
    ULONG_PTR count = capacity;
    DWORD granularity = 0u;
    if (!queryFn(reinterpret_cast<PVOID>(heapBase), directBytes,
                 pages, &count, &granularity, TRUE) ||
        count > capacity) {
        return false;
    }
    if (count == 0u) return true;
    if (granularity != kPageBytes) return false;
    for (ULONG_PTR i = 0u; i < count; ++i) {
        const auto page = reinterpret_cast<uintptr_t>(pages[i]);
        if (page < firstPage || page >= heapEnd || (page & (kPageBytes - 1u)) != 0u) return false;
        const SIZE_T from = (std::max)(page, heapBase) - heapBase;
        const SIZE_T to = page + (std::min)(heapEnd - page, kPageBytes) - heapBase;
        const UINT begin = static_cast<UINT>(from / stride);
        const UINT end = (std::min)(slots, static_cast<UINT>((to - 1u) / stride + 1u));
        if (!visit(begin, end)) return false;
    }
    return true;
}

inline LONGLONG QpcNow() noexcept
{
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline LONGLONG QpcTicksForTenthMs(LONGLONG tenthsMs) noexcept
{
    static const LONGLONG kFreq = []() noexcept {
        LARGE_INTEGER freq{};
        ::QueryPerformanceFrequency(&freq);
        return freq.QuadPart;
    }();
    return (kFreq > 0LL) ? ((kFreq * tenthsMs) / 10000LL) : (tenthsMs * 1000LL);
}

struct UdPopProfCounters {
    UINT64 syncTicks = 0ull, syncDirTicks = 0ull, syncCbvTicks = 0ull, syncMatTicks = 0ull;
    UINT64 copyTicks = 0ull, copyRuns = 0ull, stripeLocks = 0ull;
    UINT64 syncCalls = 0ull, syncDirCalls = 0ull, syncCbvCalls = 0ull, syncMatCalls = 0ull;
    UINT64 xrayHitLockTicks = 0ull, xrayHitPostTicks = 0ull;
    UINT64 xrayHitPostMarkTicks = 0ull, xrayHitPostShdTicks = 0ull;
    UINT64 xrayFillTicks = 0ull, xrayDispTicks = 0ull;
    UINT64 xrayOvHits = 0ull, xrayOvMisses = 0ull, xrayOvPurgeAborts = 0ull;
    UINT64 ovHitBufAccessCopies = 0ull, ovHitBufAccessCopyTicks = 0ull;
    UINT64 ovFillBufAccessCopies = 0ull, ovFillBufAccessCopyTicks = 0ull;
    UINT64 ovEntryMoves = 0ull, ovEntryResets = 0ull;
    template <typename StatsT>
    void Flush(StatsT& stats, UINT64 elapsed, UINT64& parentPopTicks) const noexcept
    {
        parentPopTicks += elapsed;
        const UINT64 sub = syncTicks + copyTicks;
        const UINT64 other = (elapsed > sub) ? (elapsed - sub) : 0ull;
        auto add = [](std::atomic<UINT64>& dst, UINT64 v) noexcept {
            if (v) dst.fetch_add(v, std::memory_order_relaxed);
        };
        add(stats.profUdSyncTicks, syncTicks);
        add(stats.profUdSyncDirTicks, syncDirTicks);
        add(stats.profUdSyncCbvTicks, syncCbvTicks);
        add(stats.profUdSyncMatTicks, syncMatTicks);
        add(stats.profUdCopyTicks, copyTicks);
        add(stats.profUdPopOtherTicks, other);
        add(stats.profUdCopyRuns, copyRuns);
        add(stats.profUdStripeLocks, stripeLocks);
        add(stats.profUdSyncCalls, syncCalls);
        add(stats.profUdSyncDirCalls, syncDirCalls);
        add(stats.profUdSyncCbvCalls, syncCbvCalls);
        add(stats.profUdSyncMatCalls, syncMatCalls);
        add(stats.xrayPopHitLockTicks, xrayHitLockTicks);
        add(stats.xrayPopHitPostTicks, xrayHitPostTicks);
        add(stats.xrayPopHitPostMarkTicks, xrayHitPostMarkTicks);
        add(stats.xrayPopHitPostShdTicks, xrayHitPostShdTicks);
        add(stats.xrayPopFillTicks, xrayFillTicks);
        add(stats.xrayPopDispTicks, xrayDispTicks);
        add(stats.xrayOvHits, xrayOvHits);
        add(stats.xrayOvMisses, xrayOvMisses);
        add(stats.xrayOvPurgeAborts, xrayOvPurgeAborts);
        add(stats.xrayOvHitBufAccessCopies, ovHitBufAccessCopies);
        add(stats.xrayOvHitBufAccessCopyTicks, ovHitBufAccessCopyTicks);
        add(stats.xrayOvFillBufAccessCopies, ovFillBufAccessCopies);
        add(stats.xrayOvFillBufAccessCopyTicks, ovFillBufAccessCopyTicks);
        add(stats.xrayOvEntryMoves, ovEntryMoves);
        add(stats.xrayOvEntryResets, ovEntryResets);
    }
};

inline bool CpuMirrorTokensEqualFast(
    const ScarlettDescriptorBridge::CpuMirrorToken* a,
    const ScarlettDescriptorBridge::CpuMirrorToken* b,
    UINT count) noexcept
{
    static_assert(sizeof(ScarlettDescriptorBridge::CpuMirrorToken) == 32u);
#if defined(_M_X64) || defined(__x86_64__)
    static const bool s_hasAvx2 = []() noexcept -> bool {
        int info[4]{};
        __cpuid(info, 0);
        if (info[0] < 7) return false;
        int ext[4]{};
        __cpuidex(ext, 7, 0);
        return (ext[1] & (1 << 5)) != 0;
    }();
    if (s_hasAvx2) {
        const auto* pa = reinterpret_cast<const __m256i*>(a);
        const auto* pb = reinterpret_cast<const __m256i*>(b);
        __m256i diff = _mm256_setzero_si256();
        for (UINT i = 0u; i < count; ++i) {
            const __m256i va = _mm256_loadu_si256(pa + i);
            const __m256i vb = _mm256_loadu_si256(pb + i);
            diff = _mm256_or_si256(diff, _mm256_xor_si256(va, vb));
        }
        const bool eq = (_mm256_testz_si256(diff, diff) != 0);
        _mm256_zeroupper();
        return eq;
    }
#endif
    return std::memcmp(a, b, static_cast<size_t>(count) * sizeof(ScarlettDescriptorBridge::CpuMirrorToken)) == 0;
}

} // namespace

namespace {

// Publication-time texture view facts travel from BuildSlotBufferAccessFrom*
// to AppendSlotAccessToSummary (and through the overflow descriptor cache,
// which stores SlotBufferAccessInfo by value) in fields that are unused for
// texture views. AppendSlotAccessToSummary decodes them only for texture
// slots; buffer slots never use this encoding. The slots are passed by
// field reference because SlotBufferAccessInfo is a private nested type.
struct TextureViewFactSlots {
    UINT64& titleBaseAddr;
    UINT64& bindingToken;
    UINT64& byteOffset;
    UINT64& byteLength;
    uint32_t& elementStride;
    UINT64& uavElemBytes;
    UINT64& uavBeginBytes;
};

inline void EncodeTextureViewFacts(
    TextureViewFactSlots& slots,
    d3d12_internal::TextureViewDimension dimension, DXGI_FORMAT format,
    UINT firstMipLevel, UINT mipLevelCount, UINT firstArraySlice,
    UINT arraySliceCount, UINT planeSlice) noexcept
{
    slots.titleBaseAddr = static_cast<UINT64>(dimension);
    slots.bindingToken = static_cast<UINT64>(format);
    slots.byteOffset = static_cast<UINT64>(firstMipLevel);
    slots.byteLength = static_cast<UINT64>(mipLevelCount);
    slots.elementStride = firstArraySlice;
    slots.uavElemBytes = static_cast<UINT64>(arraySliceCount);
    slots.uavBeginBytes = static_cast<UINT64>(planeSlice);
}

} // namespace

ScarlettDescriptorBridge::SlotBufferAccessInfo
ScarlettDescriptorBridge::BuildSlotBufferAccessFromSrv(
    ID3D12Resource* retainedRes,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    const UavShadowEntry& shadowEntry,
    const BufferViewProjection& projection,
    bool hasUnresolvedSource) noexcept
{
    SlotBufferAccessInfo info{};
    if (srvDesc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        if (retainedRes != nullptr) {
            info.isTextureView = 1u;
            info.textureResource = retainedRes;
            info.textureTitleAddr = projection.titleVa;
            info.nativeDesc = retainedRes->GetDesc();
            info.hasNativeDesc = true;
            TextureViewFactSlots texSlots{info.titleBaseAddr, info.bindingToken, info.byteOffset,
                info.byteLength, info.elementStride, info.uavElemBytes, info.uavBeginBytes};
            using TexDim = d3d12_internal::TextureViewDimension;
            switch (srvDesc.ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture1D, srvDesc.Format,
                    srvDesc.Texture1D.MostDetailedMip, srvDesc.Texture1D.MipLevels, 0u, 1u, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture1DArray, srvDesc.Format,
                    srvDesc.Texture1DArray.MostDetailedMip, srvDesc.Texture1DArray.MipLevels,
                    srvDesc.Texture1DArray.FirstArraySlice, srvDesc.Texture1DArray.ArraySize, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2D, srvDesc.Format,
                    srvDesc.Texture2D.MostDetailedMip, srvDesc.Texture2D.MipLevels, 0u, 1u,
                    srvDesc.Texture2D.PlaneSlice);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DArray, srvDesc.Format,
                    srvDesc.Texture2DArray.MostDetailedMip, srvDesc.Texture2DArray.MipLevels,
                    srvDesc.Texture2DArray.FirstArraySlice, srvDesc.Texture2DArray.ArraySize,
                    srvDesc.Texture2DArray.PlaneSlice);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DMS, srvDesc.Format, 0u, 1u, 0u, 1u, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DMSArray, srvDesc.Format, 0u, 1u,
                    srvDesc.Texture2DMSArray.FirstArraySlice, srvDesc.Texture2DMSArray.ArraySize, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture3D, srvDesc.Format,
                    srvDesc.Texture3D.MostDetailedMip, srvDesc.Texture3D.MipLevels, 0u, 0u, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                EncodeTextureViewFacts(texSlots, TexDim::TextureCube, srvDesc.Format,
                    srvDesc.TextureCube.MostDetailedMip, srvDesc.TextureCube.MipLevels, 0u, 1u, 0u);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::TextureCubeArray, srvDesc.Format,
                    srvDesc.TextureCubeArray.MostDetailedMip, srvDesc.TextureCubeArray.MipLevels,
                    srvDesc.TextureCubeArray.First2DArrayFace, srvDesc.TextureCubeArray.NumCubes, 0u);
                break;
            case D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE:
                EncodeTextureViewFacts(texSlots, TexDim::RaytracingAccelerationStructure, srvDesc.Format,
                    0u, 1u, 0u, 1u, 0u);
                break;
            default:
                // UNKNOWN/default dimensions carry no complete mip/array
                // window in the union; stay unknown so the summary marks
                // the texture access incomplete instead of guessing.
                EncodeTextureViewFacts(texSlots, TexDim::Unknown, srvDesc.Format, 0u, 0u, 0u, 0u, 0u);
                break;
            }
        }
        return info;
    }
    using F = d3d12_internal::ResourceAccessFlags;
    uint16_t flags = d3d12_internal::ResourceAccessFlagBits(F::ReadSrv);
    ID3D12Resource* effectiveRes = retainedRes;
    UINT64 offset = 0ull;
    UINT64 length = 0ull;
    uint32_t stride = 0u;
    if (shadowEntry.readOnly && shadowEntry.sourceNativeResource && shadowEntry.copyByteSize > 0ull) {
        effectiveRes = shadowEntry.sourceNativeResource.Get();
        offset = shadowEntry.srcByteOffset;
        length = shadowEntry.copyByteSize;
        stride = 4u;
        flags |= d3d12_internal::ResourceAccessFlagBits(F::HasShadow);
    } else {
        ComputeBufferViewByteSpan(
            srvDesc.Buffer.FirstElement, srvDesc.Buffer.NumElements, srvDesc.Format,
            srvDesc.Buffer.StructureByteStride, (srvDesc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0,
            offset, length, stride);
    }
    if (!effectiveRes) {
        // Verified NULL buffer SRV (matches InspectCpuMirrorBufferSrvEx -> NotBuffer).
        return info;
    }
    if (hasUnresolvedSource) {
        info.unresolved = 2u; // A native shadow requires its original source window.
        return info;
    }
    info.nativeBuffer = effectiveRes;
    info.elementStride = stride;
    if (projection.token != 0ull) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::ProjectedBuffer);
        info.bindingToken = projection.token;
        info.titleBaseAddr = projection.titleVa;
        info.byteOffset = 0ull;
        info.byteLength = length;
    } else {
        info.byteOffset = offset;
        info.byteLength = length;
    }
    if (info.byteLength == 0ull) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::UnboundedSpan);
    }
    info.flags = flags;
    return info;
}

ScarlettDescriptorBridge::SlotBufferAccessInfo
ScarlettDescriptorBridge::BuildSlotBufferAccessFromUav(
    ID3D12Resource* retainedRes,
    ID3D12Resource* retainedCounter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& uavDesc,
    const UavShadowEntry& shadowEntry,
    const BufferViewProjection& projection) noexcept
{
    SlotBufferAccessInfo info{};
    // Capture ParseNativeUavViewBasic facts once (single GetDesc snapshot);
    // alias/deferred consumers reuse them from the summary instead of
    // re-parsing this view on every draw/dispatch.
    info.hasUavParse = true;
    if (retainedRes != nullptr) {
        info.nativeDesc = retainedRes->GetDesc();
        info.hasNativeDesc = true;
        info.uavFetchedResourceDesc = true;
    }
    const bool defaultView = uavDesc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN;
    info.uavIsBufferView = uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER ||
        (defaultView && info.hasNativeDesc &&
         info.nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    // Canonical buffer facts, computed once for both consumers below. The
    // byte-span consumer keeps ComputeBufferViewByteSpan policy (structured
    // stride first, typed-format size, 4-byte fallback); the UAV-parse
    // consumer keeps ParseNativeUavViewBasic policy (RAW first, estimated
    // format size, joint first+count overflow check). The policies differ
    // for RAW+stride, typeless formats, and formats the estimator does not
    // know, so both element sizes are retained; begin/span reuse the
    // canonical products when the two sizes agree.
    UINT64 bufOffset = 0ull;
    UINT64 bufLength = 0ull;
    uint32_t bufStride = 0u;
    if (uavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        const bool isRawUav = (uavDesc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0u;
        UINT64 canonElemBytes = 0ull;
        ComputeBufferViewByteSpan(
            uavDesc.Buffer.FirstElement, uavDesc.Buffer.NumElements, uavDesc.Format,
            uavDesc.Buffer.StructureByteStride, isRawUav, bufOffset, bufLength, bufStride, &canonElemBytes);
        UINT64 elemBytes = 0ull;
        if (isRawUav) {
            elemBytes = 4ull;
        } else if (uavDesc.Buffer.StructureByteStride != 0u) {
            elemBytes = static_cast<UINT64>(uavDesc.Buffer.StructureByteStride);
        } else {
            elemBytes = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(uavDesc.Format);
        }
        info.uavElemBytes = elemBytes;
        if (elemBytes != 0ull && uavDesc.Buffer.NumElements != 0u &&
            uavDesc.Buffer.FirstElement <= UINT64_MAX / elemBytes &&
            static_cast<UINT64>(uavDesc.Buffer.NumElements) <=
                (UINT64_MAX / elemBytes) - uavDesc.Buffer.FirstElement) {
            if (elemBytes == canonElemBytes) {
                info.uavBeginBytes = bufOffset;
                info.uavRawSpanBytes = bufLength;
            } else {
                info.uavBeginBytes = static_cast<UINT64>(uavDesc.Buffer.FirstElement) * elemBytes;
                info.uavRawSpanBytes = static_cast<UINT64>(uavDesc.Buffer.NumElements) * elemBytes;
            }
            info.uavRangeValid = true;
        }
    }
    if (uavDesc.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        if (retainedRes != nullptr) {
            info.isTextureView = 1u;
            info.textureResource = retainedRes;
            info.textureTitleAddr = projection.titleVa;
            info.counterBuffer = retainedCounter;
            TextureViewFactSlots texSlots{info.titleBaseAddr, info.bindingToken, info.byteOffset,
                info.byteLength, info.elementStride, info.uavElemBytes, info.uavBeginBytes};
            using TexDim = d3d12_internal::TextureViewDimension;
            switch (uavDesc.ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture1D, uavDesc.Format,
                    uavDesc.Texture1D.MipSlice, 1u, 0u, 1u, 0u);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture1DArray, uavDesc.Format,
                    uavDesc.Texture1DArray.MipSlice, 1u,
                    uavDesc.Texture1DArray.FirstArraySlice, uavDesc.Texture1DArray.ArraySize, 0u);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2D, uavDesc.Format,
                    uavDesc.Texture2D.MipSlice, 1u, 0u, 1u, uavDesc.Texture2D.PlaneSlice);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DArray, uavDesc.Format,
                    uavDesc.Texture2DArray.MipSlice, 1u,
                    uavDesc.Texture2DArray.FirstArraySlice, uavDesc.Texture2DArray.ArraySize,
                    uavDesc.Texture2DArray.PlaneSlice);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DMS:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DMS, uavDesc.Format, 0u, 1u, 0u, 1u, 0u);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DMSARRAY:
                EncodeTextureViewFacts(texSlots, TexDim::Texture2DMSArray, uavDesc.Format, 0u, 1u,
                    uavDesc.Texture2DMSArray.FirstArraySlice, uavDesc.Texture2DMSArray.ArraySize, 0u);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                EncodeTextureViewFacts(texSlots, TexDim::Texture3D, uavDesc.Format,
                    uavDesc.Texture3D.MipSlice, 1u,
                    uavDesc.Texture3D.FirstWSlice, uavDesc.Texture3D.WSize, 0u);
                break;
            default:
                // UNKNOWN/default UAV dimensions have no complete window
                // in the union; stay unknown (see the SRV branch above).
                EncodeTextureViewFacts(texSlots, TexDim::Unknown, uavDesc.Format, 0u, 0u, 0u, 0u, 0u);
                break;
            }
        }
        return info;
    }
    if (!retainedRes) {
        info.unresolved = 1u; // Unresolved UAV (non-buffer-SRV)
        return info;
    }
    using F = d3d12_internal::ResourceAccessFlags;
    uint16_t flags = d3d12_internal::ResourceAccessFlagBits(F::WriteUav);
    if (retainedCounter != nullptr) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::HasCounter);
    }
    if (shadowEntry.shadowResource != nullptr) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::HasShadow);
    }
    info.nativeBuffer = retainedRes;
    info.counterBuffer = retainedCounter;
    info.elementStride = bufStride;
    if (projection.token != 0ull) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::ProjectedBuffer);
        info.bindingToken = projection.token;
        info.titleBaseAddr = projection.titleVa;
        info.byteOffset = 0ull;
        info.byteLength = bufLength;
    } else {
        info.byteOffset = bufOffset;
        info.byteLength = bufLength;
    }
    if (info.byteLength == 0ull) {
        flags |= d3d12_internal::ResourceAccessFlagBits(F::UnboundedSpan);
    }
    info.flags = flags;
    return info;
}

void ScarlettDescriptorBridge::AppendSlotAccessToSummary(
    UINT relSlot,
    const SlotBufferAccessInfo& slotInfo,
    const ScarlettResourceAddressRegistry* registry,
    bool regQuiescent,
    d3d12_internal::TableResourceAccessSummary& summary)
{
    if (slotInfo.unresolved != 0u) {
        summary.hasDynamicOrUnresolvedSlot = true;
        summary.hasCompleteTextureAccess = false;
        if ((slotInfo.unresolved & 2u) != 0u) {
            summary.NoteUnresolvedBufferSrv(relSlot,
                d3d12_internal::UnresolvedBufferSrvReason::MissingSourceWindow);
        }
        return;
    }
    if (slotInfo.isTextureView != 0u) {
        summary.hasTextureSrvOrUav = true;
        const bool isTextureDesc = slotInfo.hasNativeDesc &&
            slotInfo.nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_UNKNOWN &&
            slotInfo.nativeDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
        if (slotInfo.textureResource != nullptr && isTextureDesc) {
            d3d12_internal::TextureAccessEntry texEntry{};
            texEntry.slot = relSlot;
            texEntry.resource = slotInfo.textureResource;
            texEntry.titleAddr = slotInfo.textureTitleAddr;
            texEntry.nativeDesc = slotInfo.nativeDesc;
            texEntry.isUav = slotInfo.hasUavParse;
            // Decode the view window saved when the native slot was published.
            // Unknown dimensions keep viewKnown false and force exact token inspection.
            const UINT64 dimValue = slotInfo.titleBaseAddr;
            const bool dimValid = dimValue <= static_cast<UINT64>(
                d3d12_internal::TextureViewDimension::RaytracingAccelerationStructure);
            const bool windowValid = slotInfo.byteOffset <= 0xFFFFFFFFull &&
                slotInfo.byteLength <= 0xFFFFFFFFull &&
                slotInfo.uavElemBytes <= 0xFFFFFFFFull;
            texEntry.viewDimension = dimValid
                ? static_cast<d3d12_internal::TextureViewDimension>(dimValue)
                : d3d12_internal::TextureViewDimension::Unknown;
            texEntry.viewFormat = static_cast<DXGI_FORMAT>(slotInfo.bindingToken);
            texEntry.firstMipLevel = static_cast<UINT>(slotInfo.byteOffset);
            texEntry.mipLevelCount = static_cast<UINT>(slotInfo.byteLength);
            texEntry.firstArraySlice = slotInfo.elementStride;
            texEntry.arraySliceCount = static_cast<UINT>(slotInfo.uavElemBytes);
            texEntry.planeSlice = static_cast<UINT>(slotInfo.uavBeginBytes);
            texEntry.viewKnown = dimValid && windowValid &&
                texEntry.viewDimension != d3d12_internal::TextureViewDimension::Unknown &&
                slotInfo.uavBeginBytes <= 0xFFFFFFFFull;
            if (!texEntry.viewKnown) {
                summary.hasCompleteTextureAccess = false;
            }
            summary.textureEntries.push_back(texEntry);
        } else if (slotInfo.textureResource == nullptr || !slotInfo.hasNativeDesc ||
                   slotInfo.nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
            // Texture-branch slot without a usable resource/description has
            // no entry; a buffer-dimension resource here is a whole-resource
            // (UNKNOWN) buffer view, not a texture access.
            summary.hasCompleteTextureAccess = false;
        }
    }
    if (slotInfo.hasUavParse) {
        ID3D12Resource* const uavResource = slotInfo.nativeBuffer != nullptr
            ? slotInfo.nativeBuffer : slotInfo.textureResource;
        if (uavResource != nullptr) {
            d3d12_internal::UavAccessEntry uavEntry{};
            uavEntry.resource = uavResource;
            uavEntry.counterBuffer = slotInfo.counterBuffer;
            uavEntry.relativeSlot = relSlot;
            uavEntry.isBufferView = slotInfo.uavIsBufferView;
            uavEntry.fetchedResourceDesc = slotInfo.uavFetchedResourceDesc;
            uavEntry.rangeValid = slotInfo.uavRangeValid;
            uavEntry.elemBytes = slotInfo.uavElemBytes;
            uavEntry.beginBytes = slotInfo.uavBeginBytes;
            uavEntry.rawSpanBytes = slotInfo.uavRawSpanBytes;
            if (slotInfo.isTextureView != 0u) {
                // Texture slots reuse uavElemBytes/uavBeginBytes to carry
                // view facts (see EncodeTextureViewFacts); the stored UAV
                // parse facts are buffer-view-only and stay zero here.
                uavEntry.elemBytes = 0ull;
                uavEntry.beginBytes = 0ull;
                uavEntry.rawSpanBytes = 0ull;
            }
            if (slotInfo.uavFetchedResourceDesc) {
                uavEntry.resourceDesc = slotInfo.nativeDesc;
            }
            summary.uavEntries.push_back(uavEntry);
        }
    }
    if (!slotInfo.nativeBuffer || slotInfo.flags == 0u) {
        return;
    }
    using F = d3d12_internal::ResourceAccessFlags;
    const bool isReadSrv = d3d12_internal::HasResourceAccessFlag(slotInfo.flags, F::ReadSrv);
    const bool isWriteUav = d3d12_internal::HasResourceAccessFlag(slotInfo.flags, F::WriteUav);
    const bool isProjected = d3d12_internal::HasResourceAccessFlag(slotInfo.flags, F::ProjectedBuffer);

    d3d12_internal::BufferAccessEntry entry{};
    entry.nativeBuffer = slotInfo.nativeBuffer;
    entry.counterBuffer = slotInfo.counterBuffer;
    entry.bindingToken = slotInfo.bindingToken;
    entry.titleBaseAddr = slotInfo.titleBaseAddr;
    entry.byteOffset = slotInfo.byteOffset;
    entry.byteLength = slotInfo.byteLength;
    entry.elementStride = slotInfo.elementStride;
    entry.relativeSlot = relSlot;
    entry.flags = slotInfo.flags;

    if (isReadSrv) {
        if (registry != nullptr && regQuiescent) {
            ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
            if (isProjected) {
                if (slotInfo.titleBaseAddr >= 0x10000ull &&
                    registry->TryPeekBufferMetadataAtAddress(
                        slotInfo.nativeBuffer, slotInfo.titleBaseAddr, spanMeta, slotInfo.bindingToken) &&
                    spanMeta.isProjectedBuffer && spanMeta.baseAddress != 0ull &&
                    spanMeta.offset < spanMeta.backingBytes) {
                    const UINT64 avail = spanMeta.backingBytes - spanMeta.offset;
                    entry.titleBaseAddr = spanMeta.baseAddress;
                    entry.backingBytes = spanMeta.backingBytes;
                    entry.bindingToken = spanMeta.token;
                    entry.nativeBaseOffset = spanMeta.nativeBaseOffset;
                    entry.byteOffset = spanMeta.offset;
                    entry.byteLength = (slotInfo.byteLength != 0ull)
                        ? (std::min)(slotInfo.byteLength, avail) : avail;
                    entry.flags &= static_cast<uint16_t>(~d3d12_internal::ResourceAccessFlagBits(F::UnboundedSpan));
                    entry.flags |= d3d12_internal::ResourceAccessFlagBits(F::ResolvedBacking);
                } else {
                    // Retain unresolved projected entry for P02-B TryPeekBufferMetadataAtAddress re-peek.
                    summary.hasDynamicOrUnresolvedSlot = true;
                }
            } else {
                if (registry->TryPeekUnprojectedBufferMetadata(slotInfo.nativeBuffer, spanMeta) &&
                    spanMeta.baseAddress != 0ull && spanMeta.backingBytes != 0ull) {
                    entry.titleBaseAddr = spanMeta.baseAddress;
                    entry.backingBytes = spanMeta.backingBytes;
                    entry.bindingToken = spanMeta.token;
                    entry.nativeBaseOffset = 0ull;
                    if (entry.byteOffset >= spanMeta.backingBytes) {
                        if (!isWriteUav) {
                            entry.flags |= d3d12_internal::ResourceAccessFlagBits(F::UnregisteredAtCapture);
                        } else {
                            entry.byteOffset = 0ull;
                            entry.byteLength = spanMeta.backingBytes;
                            entry.flags &= static_cast<uint16_t>(~d3d12_internal::ResourceAccessFlagBits(F::UnboundedSpan));
                            entry.flags |= d3d12_internal::ResourceAccessFlagBits(F::ResolvedBacking);
                        }
                    } else {
                        const UINT64 avail = spanMeta.backingBytes - entry.byteOffset;
                        entry.byteLength = (slotInfo.byteLength != 0ull)
                            ? (std::min)(slotInfo.byteLength, avail) : avail;
                        entry.flags &= static_cast<uint16_t>(~d3d12_internal::ResourceAccessFlagBits(F::UnboundedSpan));
                        entry.flags |= d3d12_internal::ResourceAccessFlagBits(F::ResolvedBacking);
                    }
                } else {
                    // Retain unregistered buffer so P02-B can skip at capture epoch and re-peek if registered later.
                    entry.flags |= d3d12_internal::ResourceAccessFlagBits(F::UnregisteredAtCapture);
                }
            }
        } else {
            summary.hasDynamicOrUnresolvedSlot = true;
        }
    }

    if (isReadSrv) {
        ++summary.bufferReadCount;
        constexpr uint16_t kCaptureProof = d3d12_internal::ResourceAccessFlagBits(F::ResolvedBacking) |
            d3d12_internal::ResourceAccessFlagBits(F::UnregisteredAtCapture);
        summary.hasCompleteBufferBackingProof &= (entry.flags & kCaptureProof) != 0u;
    }
    summary.bufferEntries.push_back(entry);
}

Microsoft::WRL::ComPtr<ScarlettDescriptorBridge::DynamicTableLease>
ScarlettDescriptorBridge::LeaseDynamicViews(const Heap& heap, UINT count,
                                            bool fromHighEnd,
                                            DynamicTablePool::AllocationFailure* failure,
                                            bool allowWideZoneSpill) const noexcept
{
    if (failure) *failure = {};
    if (!heap.dynamicPool_) return {};
    ComPtr<DynamicTableLease> lease;
    lease.Attach(new (std::nothrow) DynamicTableLease());
    if (!lease) return {};
    // Pack small/medium leases (<=128 slots) and explicitly tagged tail reservations
    // at the high end so wide tables (>128 slots) coalesce cleanly at the low end.
    UINT base = 0u;
    const bool useHighEnd = fromHighEnd || (count <= 128u);
    if (!heap.dynamicPool_->AllocateDynamicSlice(
            count, base, useHighEnd, failure, allowWideZoneSpill)) {
        return {};
    }
    lease->pool_ = heap.dynamicPool_;
    lease->visible_ = heap.visible_;
    lease->base_ = base;
    lease->count_ = count;
    return lease;
}

void ScarlettDescriptorBridge::DynamicTableLease::TrackUmaBacking(const UmaBackingSpan& backing)
{
    if (backing.retired && (umaBackingFlags_.empty() || umaBackingFlags_.back() != backing.retired)) {
        umaBackingFlags_.push_back(backing.retired);
    }
}

bool ScarlettDescriptorBridge::DynamicTableLease::HasRetiredUmaBacking() const noexcept
{
    return std::any_of(umaBackingFlags_.begin(), umaBackingFlags_.end(), [](const auto& retired) noexcept {
        return retired->load(std::memory_order_acquire);
    });
}

void ScarlettDescriptorBridge::DynamicTableLease::AppendRetainedResources(std::vector<IUnknown*>& objects) const
{
    for (uint8_t i = 0u; i < inlineResourceCount_; ++i) objects.push_back(inlineResources_[i].Get());
    for (const auto& resource : resources_) objects.push_back(resource.Get());
    for (const auto& view : views_) {
        if (!view) continue;
        if (view->resource) objects.push_back(view->resource.Get());
        if (view->counter) objects.push_back(view->counter.Get());
        if (view->viewAddressSource) objects.push_back(view->viewAddressSource.Get());
    }
    for (const auto& shadow : uavShadows_) {
        if (shadow.sourceNativeResource) objects.push_back(shadow.sourceNativeResource.Get());
        if (shadow.shadowResource) objects.push_back(shadow.shadowResource.Get());
    }
}

ScarlettDescriptorBridge::DynamicTableLease::~DynamicTableLease()
{
    if (directCbvPinTable_) {
        for (uint8_t i = 0u; i < inlineDirectCbvCount_; ++i) directCbvPinTable_->Unpin(inlineDirectCbvs_[i].slot);
        for (const auto& item : overflowDirectCbvs_) directCbvPinTable_->Unpin(item.slot);
    }
    if (!count_ || !pool_) return;
    // Every fresh dynamic lease overwrites its full descriptor slice before GPU use,
    // so per-lease NULL-scrubbing is unnecessary; zero the live stride slice only when written.
    if (hasNonZeroStride_ && pool_->liveStrideMapped.load(std::memory_order_acquire) != nullptr) {
        std::lock_guard<std::mutex> strideLock(pool_->strideMapMutex);
        uint32_t* const mapped = pool_->liveStrideMapped.load(std::memory_order_acquire);
        if (mapped != nullptr && base_ < Heap::kLiveStrideTableDwords) {
            const UINT zeroCount = (std::min)(count_, Heap::kLiveStrideTableDwords - base_);
            std::memset(mapped + base_, 0, SIZE_T{zeroCount} * sizeof(uint32_t));
        }
    }
    pool_->ReleaseLeaseSlice(base_, count_, this);
}

ULONG STDMETHODCALLTYPE ScarlettDescriptorBridge::DynamicTableLease::Release()
{
    const ULONG remaining = --references_;
    if (remaining == 0u) delete this;
    return remaining;
}

struct ScarlettDescriptorBridge::RetainedFrameTables {
    static constexpr size_t kMaxLeases = 16u;
    static constexpr UINT kPoolBudgetDivisor = 16u;
    using Leases = std::array<ComPtr<DynamicTableLease>, kMaxLeases>;

    void Remember(DynamicTableLease& lease) noexcept
    {
        const uint64_t observedFrame = frame.load(std::memory_order_relaxed);
        if (observedFrame == 0ull || lease.retainedFrame_.load(std::memory_order_relaxed) == observedFrame) return;

        DynamicTablePool& pool = *lease.pool_;
        std::lock_guard lock(mutex);
        const uint64_t currentFrame = frame.load(std::memory_order_relaxed);
        if (lease.retainedFrame_.load(std::memory_order_relaxed) == currentFrame) return;
        if (currentFrame < pool.frameRetentionResumeFrame) {
            lease.retainedFrame_.store(currentFrame, std::memory_order_relaxed);
            return;
        }

        ComPtr<DynamicTableLease>* vacancy = nullptr;
        UINT retainedSlots = 0u;
        for (auto& existing : leases) {
            if (existing.Get() == &lease) {
                lease.retainedFrame_.store(currentFrame, std::memory_order_relaxed);
                return;
            }
            if (!existing) {
                if (!vacancy) vacancy = &existing;
            } else if (existing->pool_.get() == &pool) {
                retainedSlots += existing->Count();
            }
        }
        // Retry a skipped admission on the next frame. Existing table sharing
        // and successful recording use exactly the same lease either way.
        lease.retainedFrame_.store(currentFrame, std::memory_order_relaxed);
        if (vacancy && retainedSlots + lease.Count() <= pool.capacity / kPoolBudgetDivisor) {
            *vacancy = &lease;
        }
    }

    void Advance() noexcept
    {
        // Release resources and return slots after unlocking the keep-alive set.
        Leases released;
        size_t count = 0u;
        {
            std::lock_guard lock(mutex);
            const uint64_t previousFrame = frame.fetch_add(1ull, std::memory_order_relaxed);
            for (auto& lease : leases) {
                if (lease && lease->retainedFrame_.load(std::memory_order_relaxed) < previousFrame) {
                    lease->retainedFrame_.store(0ull, std::memory_order_relaxed);
                    released[count++] = std::move(lease);
                }
            }
        }
    }

    bool DiscardPool(const DynamicTablePool& pool, bool detach = false) noexcept
    {
        Leases released;
        size_t count = 0u;
        {
            std::lock_guard lock(mutex);
            // Do not let a concurrent recorder repin discarded slots while a
            // pressured allocator retries. Heap teardown closes admission permanently.
            pool.frameRetentionResumeFrame = (std::max)(pool.frameRetentionResumeFrame,
                detach ? UINT64_MAX : frame.load(std::memory_order_relaxed) + uint64_t{1});
            for (auto& lease : leases) {
                if (lease && lease->pool_.get() == &pool) {
                    lease->retainedFrame_.store(0ull, std::memory_order_relaxed);
                    released[count++] = std::move(lease);
                }
            }
        }
        return count != 0u;
    }

    std::atomic<uint64_t> frame{0ull};
    std::mutex mutex;
    Leases leases;
};

void ScarlettDescriptorBridge::InitializeFrameTableRetention() noexcept
{
    try {
        retainedFrameTables_ = std::make_shared<RetainedFrameTables>();
    } catch (const std::bad_alloc&) {
    }
}

void ScarlettDescriptorBridge::ConfigureFrameTablePool(DynamicTablePool& pool) const noexcept
{
    if (!retainedFrameTables_) return;
    pool.retainedFrameTables = retainedFrameTables_;
    pool.discardFrameReferences = [](const DynamicTablePool& target) noexcept {
        const auto tables = target.retainedFrameTables.lock();
        return tables && tables->DiscardPool(target);
    };
}

void ScarlettDescriptorBridge::DetachFrameTablePool(DynamicTablePool& pool) noexcept
{
    if (auto tables = pool.retainedFrameTables.lock()) {
        tables->DiscardPool(pool, true);
    }
}

void ScarlettDescriptorBridge::AdvanceRetainedTableFrame() noexcept
{
    if (retainedFrameTables_) retainedFrameTables_->Advance();
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex, D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease, bool requireFullSpan, bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots, UINT* outResolvedCount,
    std::span<const CpuMirrorToken> preScannedTokens, bool reuseOnly,
    const TableMutationStamp* initialSnapshotStamp) const noexcept
{
    return ResolveGpuTableForTranslated(titleHandle, tableCount, outGpu, outVisibleHeap,
        outHeapIndex, outHeapType, outLease, requireFullSpan, requireCbvSnapshot,
        halfViewRelSlots, outResolvedCount, 1u, 0u, preScannedTokens, reuseOnly,
        initialSnapshotStamp);
}

bool ScarlettDescriptorBridge::TrySnapshotTableMutationStamp(
    UINT64 titleHandle, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type,
    TableMutationStamp& outStamp) const noexcept
{
    outStamp = {};
    if (!count || !ValidType(type)) {
        return false;
    }
    std::shared_lock lock(mutex_);
    const Span span = FindCpu(type, static_cast<SIZE_T>(titleHandle), count);
    if (!span.heap) {
        return false;
    }
    outStamp = span.heap->SnapshotTableMutationStamp(span.index, count);
    return true;
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslated(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex, D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease, bool requireFullSpan, bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots, UINT* outResolvedCount,
    UINT minimumSpan, uint8_t rawUavDwordMask,
    std::span<const CpuMirrorToken> preScannedTokens, bool reuseOnly,
    const TableMutationStamp* initialSnapshotStamp) const noexcept
{
    UINT failedLeaseReq = 0u;
    std::shared_ptr<DynamicTablePool> failedPool;
    HRESULT hr = ResolveGpuTableForTranslatedOnce(
        titleHandle, tableCount, outGpu, outVisibleHeap, outHeapIndex, outHeapType, outLease,
        requireFullSpan, requireCbvSnapshot, halfViewRelSlots,
        /*allowFallbackShrink=*/false, /*allowFailLog=*/false,
        &failedLeaseReq, &failedPool, outResolvedCount, minimumSpan, rawUavDwordMask,
        preScannedTokens, reuseOnly, initialSnapshotStamp);
    if (hr == E_OUTOFMEMORY && failedPool) {
        // Drain queue retirements strictly outside Bridge::mutex_ to avoid AB-BA deadlocks.
        const bool drained = DynamicTablePool::TriggerPressureDrain(
            failedLeaseReq, failedPool.get(), /*fromHighEnd=*/failedLeaseReq <= 128u);
        // The failed attempt may have materialized slots; do not carry the
        // pre-attempt snapshot into the retry. An empty span forces the
        // fresh-read path exactly as before this parameter existed.
        hr = ResolveGpuTableForTranslatedOnce(
            titleHandle, tableCount, outGpu, outVisibleHeap, outHeapIndex, outHeapType, outLease,
            requireFullSpan, requireCbvSnapshot, halfViewRelSlots,
            /*allowFallbackShrink=*/true, /*allowFailLog=*/true,
            nullptr, nullptr, outResolvedCount, minimumSpan, rawUavDwordMask, {}, reuseOnly,
            initialSnapshotStamp);
        if (drained) failedPool->RecordPressureDrainResult(SUCCEEDED(hr));
    }
    if (SUCCEEDED(hr) && retainedFrameTables_ && outLease && *outLease && (*outLease)->frameRetentionEligible_) {
        retainedFrameTables_->Remember(*outLease->Get());
    }
    return hr;
}

bool ScarlettDescriptorBridge::AreLeasePendingVaShardsCurrent(
    const DynamicTableLease& lease,
    UINT expectedPendingRawCount) const noexcept
{
    if (expectedPendingRawCount == 0u) {
        return true;
    }
    const auto& pubs = lease.activePendingRawPublications_;
    if (pubs.size() != expectedPendingRawCount) {
        return false;
    }
    for (const auto& pub : pubs) {
        if (!IsPendingRawGuardCurrent(pub.vaShard, pub.vaEpoch)) {
            return false;
        }
    }
    return true;
}

bool ScarlettDescriptorBridge::IsAccessSummaryMirrorCurrent(
    const DynamicTableLease* lease,
    const d3d12_internal::TableResourceAccessSummary& summary) const noexcept
{
    if (summary.summaryId == 0ull) {
        return false;
    }
    const auto cur = ReadMirrorMetadataVersion();
    if (summary.hasLazyBufferSrv) {
        const bool lazyDirectOk =
            (cur.mirror == summary.mirrorDirectVersion) ||
            (lease != nullptr &&
             lease->verifiedDirectMirrorEpoch_.load(std::memory_order_acquire) == cur.mirror);
        if (!lazyDirectOk) {
            return false;
        }
    }
    bool recordsOk = (cur.records == summary.mirrorRecordsVersion);
    if (!recordsOk && lease != nullptr) {
        const bool directOk = summary.hasCompleteBufferSrvGuards ||
            (lease->verifiedDirectMirrorEpoch_.load(std::memory_order_acquire) == cur.mirror);
        if (directOk && lease->verifiedRecordEvictEpoch_.load(std::memory_order_acquire) == cur.records) {
            recordsOk = true;
        }
    }
    if (!recordsOk && summary.hasCompleteBufferSrvGuards) {
        const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
        if (store != nullptr) {
            recordsOk = true;
            for (const auto& g : summary.bufferSrvRecordGuards) {
                if (!store->IsRecordLiveWithKind(
                        g.recordId, UnpackGen(g.kindAndGen), UnpackKind(g.kindAndGen))) {
                    recordsOk = false;
                    break;
                }
            }
        }
    }
    if (!recordsOk) {
        return false;
    }
    if (!summary.hasPendingRaw) {
        return true;
    }
    if (cur.topology == summary.mirrorTopologyVersion &&
        cur.history == summary.mirrorHistoryVersion) {
        return true;
    }
    if (summary.hasCompletePendingVaGuards) {
        for (const auto& sg : summary.pendingVaShardGuards) {
            if (!IsPendingRawGuardCurrent(sg.vaShard, sg.vaEpoch)) {
                return false;
            }
        }
        return true;
    }
    return lease != nullptr &&
        AreLeasePendingVaShardsCurrent(*lease, summary.pendingRawSlotCount);
}

bool ScarlettDescriptorBridge::IsAccessSummaryTextureSourceCurrent(
    const DynamicTableLease* lease,
    const d3d12_internal::TableResourceAccessSummary& summary,
    uint64_t currentRegistryTexEpoch,
    bool hasRegistry) const noexcept
{
    if (lease == nullptr || summary.summaryId == 0ull ||
        summary.hasDynamicOrUnresolvedSlot || !summary.hasTextureSourceEpochProof) {
        return false;
    }
    if (lease->HasUnresolvedSlot() || lease->HasLazySlot() ||
        lease->HasDeferredUmaTex() || lease->HasDeferredPlaceholder() ||
        lease->HasRetiredUmaBacking()) {
        return false;
    }
    if (hasRegistry &&
        ((currentRegistryTexEpoch & 1ull) != 0ull ||
         currentRegistryTexEpoch != summary.registryTextureMutationEpoch)) {
        return false;
    }
    const auto curEpochs = SnapshotMirrorEpochs();
    if (curEpochs.directMirror != summary.mirrorDirectVersion ||
        curEpochs.recordEvict != summary.recordEvictEpoch ||
        curEpochs.deferredTexEvict != summary.deferredTexEvictEpoch ||
        curEpochs.vaInvalidation != summary.vaInvalidationEpoch ||
        curEpochs.vaTopology != summary.vaTopologyEpoch) {
        return false;
    }
    if (!summary.hasPendingRaw) {
        return true;
    }
    const auto curMeta = ReadMirrorMetadataVersion();
    if (curMeta.history != summary.mirrorHistoryVersion) {
        return false;
    }
    if (summary.hasCompletePendingVaGuards) {
        for (const auto& sg : summary.pendingVaShardGuards) {
            if (!IsPendingRawGuardCurrent(sg.vaShard, sg.vaEpoch)) {
                return false;
            }
        }
        return true;
    }
    return AreLeasePendingVaShardsCurrent(*lease, summary.pendingRawSlotCount);
}

HRESULT ScarlettDescriptorBridge::ResolveGpuTableForTranslatedOnce(UINT64 titleHandle, UINT tableCount,
    D3D12_GPU_DESCRIPTOR_HANDLE& outGpu, ID3D12DescriptorHeap** outVisibleHeap,
    UINT* outHeapIndex, D3D12_DESCRIPTOR_HEAP_TYPE* outHeapType,
    ComPtr<DynamicTableLease>* outLease, bool requireFullSpan, bool requireCbvSnapshot,
    std::span<const uint32_t> halfViewRelSlots, bool allowFallbackShrink, bool allowFailLog,
    UINT* outFailedLeaseReq, std::shared_ptr<DynamicTablePool>* outFailedPool,
    UINT* outResolvedCount, UINT minimumSpan, uint8_t rawUavDwordMask,
    std::span<const CpuMirrorToken> preScannedTokens, bool reuseOnly,
    const TableMutationStamp* initialSnapshotStamp) const noexcept
{
    if (outFailedLeaseReq) *outFailedLeaseReq = 0u;
    if (outResolvedCount) *outResolvedCount = 0u;
    outGpu = {};
    if (outVisibleHeap) *outVisibleHeap = nullptr;
    if (outHeapIndex) *outHeapIndex = 0u;
    if (outHeapType) *outHeapType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    if (outLease) outLease->Reset();
    const bool udProfEnabled = PhaseProfileEnabled();
    const UINT64 udTotalStart = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
    UINT64 udPopTotalTicks = 0ull;
    struct UdSetupProfGuard {
        bool enabled;
        UINT64 start;
        UINT64& popTicks;
        CpuMirrorStatCounters& stats;
        ~UdSetupProfGuard() noexcept
        {
            if (!enabled) return;
            const UINT64 elapsed = static_cast<UINT64>(QpcNow()) - start;
            const UINT64 setupOnly = (elapsed > popTicks) ? (elapsed - popTicks) : 0ull;
            if (setupOnly) stats.profUdSetupTicks.fetch_add(setupOnly, std::memory_order_relaxed);
        }
    } udSetupProfGuard{udProfEnabled, udTotalStart, udPopTotalTicks, cpuMirrorStats_};
    Heap* matchedHeap = nullptr;
    UINT index = 0u;
    UINT clampedCount = 0u;
    UINT directLimit = 0u;
    UINT failedPoolLeaseReq = 0u;
    DynamicTablePool::AllocationFailure allocationFailure{};
    struct BufferSrvFailure {
        UINT relativeSlot, sourceSlot;
        const CpuMirrorToken& token;
        const CpuMirrorRecordStore::LookupFailure& lookup;
    };
    const auto recordResolveFailure = [&](const char* reason, HRESULT hr,
                                          UINT leaseRequest = 0u, const BufferSrvFailure* srv = nullptr) noexcept -> HRESULT {
        const bool oom = hr == E_OUTOFMEMORY;
        const bool retryPending = oom && !allowFailLog &&
            failedPoolLeaseReq > 0u && allocationFailure.requested != 0u &&
            outFailedLeaseReq && outFailedPool;
        if (retryPending) {
            *outFailedLeaseReq = failedPoolLeaseReq;
            *outFailedPool = matchedHeap->dynamicPool_;
        } else {
            (oom ? cpuMirrorStats_.resolveOom : cpuMirrorStats_.resolveInv)
                .fetch_add(1ull, std::memory_order_relaxed);
        }
        // A burst of pool failures must leave the first non-OOM HRESULT visible.
        static std::atomic<UINT> s_oomLogCount{0u};
        static std::atomic<UINT> s_nonOomLogCount{0u};
        static std::atomic<UINT> s_retryLogCount{0u};
        auto& logCount = retryPending ? s_retryLogCount : (oom ? s_oomLogCount : s_nonOomLogCount);
        const UINT seq = logCount.fetch_add(1u, std::memory_order_relaxed);
        if (seq < 24u || seq == 127u || seq == 1023u || seq == 8191u || seq == 32767u) {
            const bool hasDynPool = (matchedHeap != nullptr && matchedHeap->dynamicPool_ != nullptr);
            const auto ps = hasDynPool ? matchedHeap->dynamicPool_->SnapshotTelemetry()
                                       : DynamicTablePool::Telemetry{};
            if (leaseRequest == 0u && oom) leaseRequest = failedPoolLeaseReq;
            const bool captured = oom && allocationFailure.requested != 0u;
            const char* poolState = captured
                ? (allocationFailure.requested > allocationFailure.capacity ? "request_exceeds_pool"
                   : allocationFailure.requested > allocationFailure.freeSlots ? "insufficient_slots"
                   : allocationFailure.requested > allocationFailure.largestFreeRun ? "fragmented"
                   : "allocator_invariant")
                : !leaseRequest ? "n/a" : !outLease ? "no_lease_output"
                : !hasDynPool ? "no_pool" : leaseRequest > ps.capacity ? "request_exceeds_pool"
                : "no_allocation_failure_sample";
            // Format token details only for sampled failures during sustained descriptor pressure.
            char detail[280]{};
            if (srv) {
                char observed[16] = "n/a";
                if (srv->lookup.observedGeneration) {
                    std::snprintf(observed, sizeof(observed), "%u", srv->lookup.observedGeneration);
                }
                std::snprintf(detail, sizeof(detail),
                    " slot=%u sourceSlot=%u materializeStage=%s tokenKindGen=0x%08X recordId=%u"
                    " encodedStride=%u contentHash=0x%llX observedGen=%s evictEpoch=%llu",
                    srv->relativeSlot, srv->sourceSlot, srv->lookup.stage ? srv->lookup.stage : "unclassified",
                    srv->token.kindAndGen, srv->token.view.recordId, srv->token.view.encodedStride,
                    static_cast<unsigned long long>(srv->token.view.contentHash), observed,
                    static_cast<unsigned long long>(cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire)));
            }
            char buf[1024]{};
            std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][desc_bridge][%s #%u] reason=%s hr=0x%08lX handle=0x%llX "
                "idx=%u req=%u clamp=%u log=%u direct=%u dyn=%u(%u/%u,maxRun=%u) "
                "rawBase=%u poolBase=%u srvReuse=%llu half=%zu mirror=%u type=%u full=%u cbv=%u outLease=%u "
                "oom=%llu inv=%llu leaseReq=%u poolState=%s freeRuns=%u liveLeases=%u peakUsed=%u "
                "pool=%p failReq=%u failFree=%u failMaxRun=%u failLive=%u failRuns=%u tid=%lu%s\n",
                retryPending ? "resolve_pressure" : (oom ? "resolve_fail" : "resolve_fail_non_oom"), seq + 1u,
                reason ? reason : "unknown", static_cast<unsigned long>(hr),
                static_cast<unsigned long long>(titleHandle), index, tableCount, clampedCount,
                matchedHeap ? matchedHeap->LogicalCount() : 0u, directLimit,
                hasDynPool ? 1u : 0u, ps.freeSlots, ps.capacity, ps.largestFreeRun,
                matchedHeap ? matchedHeap->RawViewsBase() : 0u,
                hasDynPool ? matchedHeap->dynamicPool_->base : 0u,
                static_cast<unsigned long long>(hasDynPool
                    ? matchedHeap->dynamicPool_->activeShareHits.load(std::memory_order_relaxed) : 0ull),
                halfViewRelSlots.size(),
                (matchedHeap && matchedHeap->mirrorXboxCpu_) ? 1u : 0u,
                matchedHeap ? static_cast<UINT>(matchedHeap->type_) : 99u,
                requireFullSpan ? 1u : 0u, requireCbvSnapshot ? 1u : 0u, outLease ? 1u : 0u,
                static_cast<unsigned long long>(cpuMirrorStats_.resolveOom.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(cpuMirrorStats_.resolveInv.load(std::memory_order_relaxed)),
                leaseRequest, poolState, ps.freeRunCount, ps.liveLeaseCount, ps.peakUsedSlots,
                hasDynPool ? static_cast<const void*>(matchedHeap->dynamicPool_.get()) : nullptr,
                captured ? allocationFailure.requested : 0u,
                captured ? allocationFailure.freeSlots : 0u,
                captured ? allocationFailure.largestFreeRun : 0u,
                captured ? allocationFailure.liveLeases : 0u,
                captured ? allocationFailure.freeRuns : 0u,
                static_cast<unsigned long>(::GetCurrentThreadId()), detail);
            ::OutputDebugStringA(buf);
            (void)AppendTelemetryFile(L".descriptors.txt", buf);
        }
        return hr;
    };
    const auto recordBufferSrvFailure = [&](UINT relativeSlot, UINT sourceSlot,
        const CpuMirrorToken& token, const CpuMirrorRecordStore::LookupFailure& failure) noexcept {
        const BufferSrvFailure srv{relativeSlot, sourceSlot, token, failure};
        return recordResolveFailure("lease_buffer_srv_materialize_failed", E_FAIL, 0u, &srv);
    };
    if (titleHandle == 0ull || tableCount == 0u) return recordResolveFailure("null_arg", E_INVALIDARG);
    BridgeSharedLockGuard lock(*this);
    const auto findVisibleHeapInList = [&](const std::vector<Heap*>& list) noexcept {
        for (Heap* heap : list) {
            if (!heap || !heap->visible_) continue;
            for (const auto& range : heap->gpuRanges_) {
                if (range.Index(titleHandle, 1u, index)) {
                    matchedHeap = heap;
                    return;
                }
            }
        }
    };
    findVisibleHeapInList(heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)]);
    if (!matchedHeap) {
        findVisibleHeapInList(heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)]);
    }
    if (!matchedHeap || index >= matchedHeap->LogicalCount()) {
        return recordResolveFailure(matchedHeap ? "index_oob" : "no_matching_heap", E_INVALIDARG);
    }
    const UINT logicalRemaining = matchedHeap->LogicalCount() - index;
    // Explicit half-view requirements are never silently dropped outside the logical heap.
    if (!halfViewRelSlots.empty() &&
        (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         std::any_of(halfViewRelSlots.begin(), halfViewRelSlots.end(),
                     [logicalRemaining](uint32_t rel) noexcept { return rel >= logicalRemaining; }))) {
        return recordResolveFailure("half_view_index_oob", E_INVALIDARG);
    }
    UINT requiredSpan = (std::max)(1u, minimumSpan);
    for (const uint32_t rel : halfViewRelSlots) requiredSpan = (std::max)(requiredSpan, rel + 1u);
    if (requiredSpan > logicalRemaining) {
        return recordResolveFailure("required_logical_span_oob", E_INVALIDARG);
    }
    clampedCount = descriptor_bridge_detail::AvailableTableSpan(
        index, (std::max)(tableCount, requiredSpan), matchedHeap->LogicalCount());
    if (requireFullSpan) {
        if (tableCount > logicalRemaining) {
            cpuMirrorStats_.drawTableSizeAnomalies.fetch_add(1ull, std::memory_order_relaxed);
        }
        requiredSpan = clampedCount;
    }
    directLimit = matchedHeap->DirectVisibleCount();
    bool sawWiderSourceLease = false;

    const auto publishTable = [&](UINT base, UINT count) noexcept {
        outGpu.ptr = matchedHeap->gpuRanges_[1].At(base);
        if (outVisibleHeap) *outVisibleHeap = matchedHeap->visible_.Get();
        if (outHeapIndex) *outHeapIndex = base;
        if (outHeapType) *outHeapType = matchedHeap->type_;
        if (outResolvedCount) *outResolvedCount = count;
    };

    // A typed buffer SRV in the primary bank also needs its RAW twin in the
    // twin bank at visibleSlot+rawViewsBase when the heap layout provides
    // one. The authoritative source is the mirror record for mirrored
    // slots and the title NativeView otherwise; other kinds keep the twin
    // published by their own materialization path.
    const auto publishRawTwinSrvForVisibleSlot = [&](UINT visibleSlot, UINT srcSlot) noexcept {
        if (!matchedHeap->HasRawTwins()) return;
        const UINT rawBase = matchedHeap->RawViewsBase();
        if (rawBase == 0u) return;
        const UINT effectiveLimit = matchedHeap->TranslatedViewHeapLimit() != 0u
            ? matchedHeap->TranslatedViewHeapLimit() : (rawBase - 1u);
        if (visibleSlot >= effectiveLimit) return;
        if (!matchedHeap->HasRawTwinSlot(visibleSlot)) return;
        const D3D12_CPU_DESCRIPTOR_HANDLE dstRaw = matchedHeap->RawTwinVisibleCpuAt(visibleSlot);
        if (dstRaw.ptr == 0u) return;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        ComPtr<ID3D12Resource> resource;
        bool found = false;
        bool triedMirrorToken = false;
        if (matchedHeap->mirrorXboxCpu_ &&
            matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
            CpuMirrorToken token{};
            if (ReadCpuMirrorSlotToken(*matchedHeap, srcSlot, token) &&
                token.magic == kCpuMirrorTokenMagic) {
                triedMirrorToken = true;
                auto resolved = token;
                if (!IsPendingRawToken(token) ||
                    ResolvePendingRawTokenForExternal(token, resolved)) {
                    if (InspectCpuMirrorBufferSrvEx(resolved, desc, resource) ==
                            BufferSrvInspectStatus::ResolvedBuffer &&
                        resource && desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                        found = true;
                    }
                }
            }
        }
        if (!found && !triedMirrorToken && matchedHeap->viewStripes_) {
            auto& stripe = matchedHeap->ViewStripe(srcSlot);
            std::lock_guard stripeLock(stripe.mutex);
            const auto it = stripe.views.find(srcSlot);
            if (it != stripe.views.end() && it->second && !it->second->unordered &&
                !it->second->cbvSnapshot && it->second->resource &&
                it->second->srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                desc = it->second->srv;
                resource = it->second->resource;
                found = true;
            }
        }
        if (!found) return;
        D3D12_SHADER_RESOURCE_VIEW_DESC rawDesc{};
        UINT64 startBytes = 0ull, spanBytes = 0ull;
        bool needsShadow = false;
        if (!TryBuildRawTwinBufferSrvDesc(desc, rawDesc, startBytes, spanBytes, needsShadow)) {
            CopyNullRawTwinToHandle(*matchedHeap, dstRaw);
            return;
        }
        if (needsShadow) return;
        if (desc.Format != DXGI_FORMAT_UNKNOWN && desc.Buffer.StructureByteStride == 0u &&
            (desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) == 0u) {
            const auto resDesc = resource->GetDesc();
            if (resDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && startBytes < resDesc.Width) {
                const UINT64 remaining = (resDesc.Width - startBytes) / 4ull;
                if (remaining > rawDesc.Buffer.NumElements && remaining <= UINT64{UINT_MAX}) {
                    rawDesc.Buffer.NumElements = static_cast<UINT>(remaining);
                }
            }
        }
        device_->CreateShaderResourceView(resource.Get(), &rawDesc, dstRaw);
    };

    // Host-restaged CBVs in a direct table must stay pinned through every submitted execution.
    struct PendingDirectCbvPin {
        UINT slot = 0u;
        bool pinned = false;
        CbvSnapshotPtr snapshot;
    };
    std::shared_ptr<DirectCbvPinTable> pendingPinTable;
    InPlaceSlotArray<PendingDirectCbvPin, 8u> inlineDirectCbvs;
    std::vector<PendingDirectCbvPin> overflowDirectCbvs;
    const auto clearPendingDirectCbvs = [&]() noexcept {
        if (inlineDirectCbvs.size() == 0u && overflowDirectCbvs.empty()) return;
        for (UINT i = 0u; i < inlineDirectCbvs.size(); ++i) {
            if (inlineDirectCbvs[i].pinned && pendingPinTable) pendingPinTable->Unpin(inlineDirectCbvs[i].slot);
            inlineDirectCbvs[i].pinned = false;
        }
        inlineDirectCbvs.clear();
        for (auto& existing : overflowDirectCbvs) {
            if (existing.pinned && pendingPinTable) pendingPinTable->Unpin(existing.slot);
            existing.pinned = false;
        }
        overflowDirectCbvs.clear();
    };
    struct PendingDirectCbvCleanupGuard {
        decltype(clearPendingDirectCbvs)& cleanup;
        ~PendingDirectCbvCleanupGuard() noexcept { cleanup(); }
    } pendingDirectCbvCleanupGuard{clearPendingDirectCbvs};
    const auto addPendingDirectCbv = [&](UINT slot, const CbvSnapshotPtr& snap) noexcept -> bool {
        for (UINT i = 0u; i < inlineDirectCbvs.size(); ++i) {
            if (inlineDirectCbvs[i].slot == slot) {
                inlineDirectCbvs[i].snapshot = snap;
                return true;
            }
        }
        for (auto& existing : overflowDirectCbvs) {
            if (existing.slot == slot) {
                existing.snapshot = snap;
                return true;
            }
        }
        if (!pendingPinTable) pendingPinTable = matchedHeap->directCbvPinTable_;
        if (!pendingPinTable || !pendingPinTable->Pin(slot)) return false;
        if (inlineDirectCbvs.size() < inlineDirectCbvs.capacity()) {
            inlineDirectCbvs.emplace_back(PendingDirectCbvPin{slot, true, snap});
            return true;
        }
        try {
            overflowDirectCbvs.push_back(PendingDirectCbvPin{slot, true, snap});
            return true;
        } catch (const std::bad_alloc&) {
            pendingPinTable->Unpin(slot);
            return false;
        }
    };
    const auto hasAnyDirtyOrPendingInRange = [&](UINT startSlot, UINT spanLen) noexcept -> bool {
        if (spanLen == 0u || startSlot >= matchedHeap->LogicalCount()) return false;
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            matchedHeap->pendingRawDirtyCount_.load(std::memory_order_acquire) != 0ull) {
            return true;
        }
        if (matchedHeap->dirtySlots_.empty()) return false;
        const UINT clamped = (std::min)(spanLen, matchedHeap->LogicalCount() - startSlot);
        const UINT lastSlot = startSlot + clamped - 1u;
        const UINT firstWord = startSlot >> 6u;
        const UINT lastWord = lastSlot >> 6u;
        for (UINT w = firstWord; w <= lastWord; ++w) {
            uint64_t bits = matchedHeap->dirtySlots_[w].load(std::memory_order_acquire);
            if (!bits) continue;
            if (w == firstWord) bits &= (~0ull << (startSlot & 63u));
            if (w == lastWord) {
                const UINT endBit = lastSlot & 63u;
                if (endBit < 63u) bits &= ((uint64_t{1} << (endBit + 1u)) - 1ull);
            }
            if (bits) return true;
        }
        return false;
    };
    const auto returnDirectVisible = [&](UINT directSyncCount,
                                         bool skipStripeCbvScan = false) noexcept -> HRESULT {
        if (!descriptor_bridge_detail::TableResultCovers(
                clampedCount, directSyncCount, outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("direct_partial_oom", E_OUTOFMEMORY);
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            directSyncCount > 0u && hasAnyDirtyOrPendingInRange(index, directSyncCount)) {
            MaterializeRange(*matchedHeap, index, directSyncCount);
        }
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !skipStripeCbvScan) {
            const auto pinStripeSlotLocked = [&](UINT slot,
                                                 const std::shared_ptr<const NativeView>& view) noexcept -> HRESULT {
                if (!view || !view->cbvSnapshot) return S_OK;
                if (!outLease) return recordResolveFailure("direct_cbv_no_owner", E_INVALIDARG);
                if (!addPendingDirectCbv(slot, view->cbvSnapshot)) {
                    return recordResolveFailure("direct_cbv_pin_oom", E_OUTOFMEMORY);
                }
                return S_OK;
            };
            if (directSyncCount <= 64u) {
                for (UINT rel = 0u; rel < directSyncCount; ++rel) {
                    const UINT slot = index + rel;
                    if (!matchedHeap->slotQuickKeys_[slot].load(std::memory_order_acquire)) continue;
                    auto& stripe = matchedHeap->ViewStripe(slot);
                    if (!stripe.cbvSnapshotCount.load(std::memory_order_acquire)) continue;
                    std::lock_guard guard(stripe.mutex);
                    const auto found = stripe.views.find(slot);
                    if (found != stripe.views.end()) {
                        const HRESULT pinHr = pinStripeSlotLocked(slot, found->second);
                        if (FAILED(pinHr)) return pinHr;
                    }
                }
            } else {
                for (UINT k = 0u; k < (std::min)(directSyncCount, kNativeViewStripeCount); ++k) {
                    auto& stripe = matchedHeap->ViewStripe(index + k);
                    if (!stripe.cbvSnapshotCount.load(std::memory_order_acquire)) continue;
                    std::lock_guard guard(stripe.mutex);
                    if (directSyncCount < stripe.views.size()) {
                        for (UINT s = index + k; s < index + directSyncCount; s += kNativeViewStripeCount) {
                            if (!matchedHeap->slotQuickKeys_[s].load(std::memory_order_acquire)) continue;
                            const auto found = stripe.views.find(s);
                            if (found != stripe.views.end()) {
                                const HRESULT pinHr = pinStripeSlotLocked(s, found->second);
                                if (FAILED(pinHr)) return pinHr;
                            }
                        }
                    } else {
                        for (const auto& [slot, view] : stripe.views) {
                            if (slot < index || slot - index >= directSyncCount || !view || !view->cbvSnapshot) continue;
                            const HRESULT pinHr = pinStripeSlotLocked(slot, view);
                            if (FAILED(pinHr)) return pinHr;
                        }
                    }
                }
            }
        }
        const UINT inlineDirectCount = inlineDirectCbvs.size();
        const UINT totalCbvPins = inlineDirectCount + static_cast<UINT>(overflowDirectCbvs.size());
        if (totalCbvPins > 0u) {
            if (!outLease) return recordResolveFailure("direct_cbv_no_owner", E_INVALIDARG);
            const bool noUavShadows = (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) == 0u);
            ComPtr<DynamicTableLease> directPins;
            directPins.Attach(new (std::nothrow) DynamicTableLease());
            if (!directPins) return recordResolveFailure("direct_cbv_lease_oom", E_OUTOFMEMORY);
            try {
                if (totalCbvPins > DynamicTableLease::kInlineDirectCbvCap) {
                    directPins->overflowDirectCbvs_.reserve(totalCbvPins - DynamicTableLease::kInlineDirectCbvCap);
                }
                directPins->directCbvPinTable_ = pendingPinTable;
                for (UINT i = 0u; i < totalCbvPins; ++i) {
                    auto& item = (i < inlineDirectCount)
                        ? inlineDirectCbvs[i] : overflowDirectCbvs[i - inlineDirectCount];
                    if (directPins->inlineDirectCbvCount_ < DynamicTableLease::kInlineDirectCbvCap) {
                        directPins->inlineDirectCbvs_[directPins->inlineDirectCbvCount_++] =
                            DynamicTableLease::DirectCbvItem{item.slot, std::move(item.snapshot)};
                    } else {
                        directPins->overflowDirectCbvs_.push_back(
                            DynamicTableLease::DirectCbvItem{item.slot, std::move(item.snapshot)});
                    }
                    item.pinned = false;
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("direct_cbv_pin_oom", E_OUTOFMEMORY);
            }
            directPins->visible_ = matchedHeap->visible_;
            directPins->base_ = index;
            directPins->count_ = directSyncCount;
            if (!noUavShadows) {
                CollectUavShadowsForGpuRange(
                    D3D12_GPU_DESCRIPTOR_HANDLE{titleHandle}, directSyncCount, directPins->uavShadows_);
            }
            *outLease = std::move(directPins);
        }
        publishTable(index, directSyncCount);
        cpuMirrorStats_.resolveDirectInPlace.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    const auto leaseExactTable = [&](UINT count) noexcept
        -> ComPtr<DynamicTableLease> {
        auto lease = LeaseDynamicViews(
            *matchedHeap, count, /*fromHighEnd=*/false,
            &allocationFailure, /*allowWideZoneSpill=*/allowFallbackShrink);
        if (!lease && allocationFailure.requested > 0u && count <= allocationFailure.capacity) {
            failedPoolLeaseReq = count;
        }
        return lease;
    };

    const auto leaseWithProgressiveCap = [&](UINT desiredCount, UINT& outLeasedCount) noexcept
        -> ComPtr<DynamicTableLease> {
        outLeasedCount = 0u;
        if (desiredCount == 0u || !matchedHeap->dynamicPool_) return {};
        const UINT poolCap = matchedHeap->dynamicPool_->capacity;
        const UINT freeSlots = matchedHeap->dynamicPool_->freeCount.load(std::memory_order_relaxed);
        if (desiredCount < requiredSpan || (requireFullSpan && desiredCount > poolCap)) return {};
        UINT initialCount = desiredCount;
        if (!requireFullSpan) {
            UINT adaptiveMax = 1024u;
            if (freeSlots < poolCap / 2u) adaptiveMax = 256u;
            if (freeSlots < poolCap / 8u) adaptiveMax = 64u;
            initialCount = (std::min)({desiredCount, poolCap, (std::max)(adaptiveMax, requiredSpan)});
            if (initialCount < requiredSpan) return {};
        }
        if (initialCount <= poolCap) {
            if (auto lease = LeaseDynamicViews(
                    *matchedHeap, initialCount, false, &allocationFailure, allowFallbackShrink)) {
                outLeasedCount = initialCount;
                return lease;
            }
            failedPoolLeaseReq = allocationFailure.requested;
        }
        if (!requireFullSpan && allowFallbackShrink) {
            for (const UINT cap : std::array<UINT, 6u>{1024u, 512u, 256u, 128u, 64u, 32u}) {
                if (cap >= initialCount || cap > poolCap || cap < requiredSpan) continue;
                if (auto lease = LeaseDynamicViews(
                        *matchedHeap, cap, false, &allocationFailure, allowFallbackShrink)) {
                    outLeasedCount = cap;
                    return lease;
                }
            }
        }
        return {};
    };

    struct PreRestagedCbvSlot {
        UINT relIdx = 0u;
        D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
        bool valid = false;
        uint64_t sig = 0ull;
        uint64_t baseSig = 0ull;
        CbvSnapshotPtr snapshot;
    };

    struct PreRestagedCbvView {
        const PreRestagedCbvSlot* contig = nullptr;
        const InPlaceSlotArray<PreRestagedCbvSlot, 64u>* inPlace = nullptr;
        UINT count = 0u;

        PreRestagedCbvView() noexcept = default;
        PreRestagedCbvView(const PreRestagedCbvSlot* arr, UINT n) noexcept : contig(arr), count(n) {}
        explicit PreRestagedCbvView(const InPlaceSlotArray<PreRestagedCbvSlot, 64u>& arr) noexcept
            : inPlace(&arr), count(arr.size()) {}

        const PreRestagedCbvSlot* Find(UINT relIdx) const noexcept
        {
            if (inPlace) {
                for (UINT k = 0u; k < count; ++k) {
                    if ((*inPlace)[k].relIdx == relIdx) return &(*inPlace)[k];
                }
                return nullptr;
            }
            if (!contig) return nullptr;
            for (UINT k = 0u; k < count; ++k) {
                if (contig[k].relIdx == relIdx) return &contig[k];
            }
            return nullptr;
        }
    };

    const auto findPreRestagedCbv = [](const PreRestagedCbvSlot* arr, UINT count,
                                       UINT relIdx) noexcept -> const PreRestagedCbvSlot* {
        return PreRestagedCbvView(arr, count).Find(relIdx);
    };

    const auto isDirectCbvUpdateSafe = [](uint64_t prevSig, bool slotNative, bool slotBound,
                                          uint64_t fullCbvSig) noexcept -> bool {
        return (prevSig == fullCbvSig && slotNative) || !slotBound;
    };

    const auto tryPrepareDirectCbvs = [&](const CpuMirrorToken* toks, UINT count,
                                          PreRestagedCbvSlot* outBuf, UINT maxBuf,
                                          UINT& ioCount) noexcept -> bool {
        std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        for (UINT i = 0u; i < count; ++i) {
            const CpuMirrorToken& tok = toks[i];
            if (tok.magic != kCpuMirrorTokenMagic ||
                UnpackKind(tok.kindAndGen) != kCpuMirrorKindCbv || tok.cbv.titleAddr == 0ull) {
                continue;
            }
            const uint32_t gen = UnpackGen(tok.kindAndGen);
            if (gen == 0u || gen != CbvTokenCheck(tok)) return false;
            if (tok.cbv.titleSize == 0u) {
                if (!IsValidCbvDesc(D3D12_CONSTANT_BUFFER_VIEW_DESC{tok.cbv.gpuVa, tok.cbv.alignedSize})) {
                    return false;
                }
                continue;
            }
            if (ioCount >= maxBuf) return false;
            const uint64_t baseSig = ComputeCpuMirrorTokenSig(tok);
            const UINT slot = index + i;
            const bool inDirectRange = (directSigs != nullptr && slot < directLimit && slot < directSigCount);
            const uint64_t prevSig = inDirectRange ? directSigs[slot].load(std::memory_order_acquire) : 0ull;
            const bool slotNative = inDirectRange &&
                (matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative);
            D3D12_CONSTANT_BUFFER_VIEW_DESC refreshed{};
            CbvSnapshotPtr snapshot;
            const bool ok = SUCCEEDED(RestageCbv(tok.cbv.titleAddr, tok.cbv.titleSize, refreshed, snapshot)) &&
                snapshot && IsValidCbvDesc(refreshed);
            if (!ok) {
                outBuf[ioCount++] = PreRestagedCbvSlot{i, refreshed, false, 0ull, baseSig, {}};
                return false;
            }
            const uint64_t fullCbvSig = ComputeCbvStateSig(tok, refreshed);
            outBuf[ioCount++] = PreRestagedCbvSlot{i, refreshed, true, fullCbvSig, baseSig, snapshot};
            if (!inDirectRange) return false;
            bool directSafe = (prevSig == fullCbvSig && slotNative);
            if (!directSafe) {
                bool slotBound = matchedHeap->IsDirectCbvSlotBound(slot);
                directSafe = isDirectCbvUpdateSafe(prevSig, slotNative, slotBound, fullCbvSig);
                if (!directSafe && slotBound && directCbvHasDrainingGen_.load(std::memory_order_acquire)) {
                    RetireCompletedDirectCbvBoundsLocked(/*allowFlip=*/false);
                    directSafe = isDirectCbvUpdateSafe(
                        prevSig, slotNative, matchedHeap->IsDirectCbvSlotBound(slot), fullCbvSig);
                }
            }
            if (!directSafe) return false;
        }
        return true;
    };

    enum class DirectCbvSyncStatus : uint8_t { Unchanged = 0u, Synced = 1u, Conflict = 2u };

    const auto syncDirectPreRestagedCbv = [&](UINT slot, const PreRestagedCbvSlot& preCbv,
                                              uint64_t sig, uint64_t baseSig) noexcept -> DirectCbvSyncStatus {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC& cbvDesc = preCbv.desc;
        if (slot >= directLimit || matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
            return DirectCbvSyncStatus::Conflict;
        }
        std::atomic<uint64_t>* const sigs = matchedHeap->EnsureLastSyncedTokenSigs();
        std::shared_ptr<const NativeView> displacedView;
        {
            auto& stripe = matchedHeap->ViewStripe(slot);
            std::lock_guard viewLock(stripe.mutex);
            CpuMirrorToken currentToken{};
            if (!ReadCpuMirrorSlotToken(*matchedHeap, slot, currentToken) ||
                currentToken.magic != kCpuMirrorTokenMagic ||
                ComputeCpuMirrorTokenSig(currentToken) != baseSig) {
                return DirectCbvSyncStatus::Conflict;
            }
            const uint64_t curSig = (sigs && slot < matchedHeap->lastSyncedTokenSigCount_)
                ? sigs[slot].load(std::memory_order_acquire) : 0ull;
            const bool curNative =
                matchedHeap->initialized_[slot].load(std::memory_order_acquire) == Heap::kSlotStateNative;
            const bool unchangedNative = (curSig == sig && curNative);
            if (!outLease || !sigs || slot >= matchedHeap->lastSyncedTokenSigCount_ ||
                (!unchangedNative && !isDirectCbvUpdateSafe(
                    curSig, curNative, matchedHeap->IsDirectCbvSlotBound(slot), sig)) ||
                !addPendingDirectCbv(slot, preCbv.snapshot)) {
                return DirectCbvSyncStatus::Conflict;
            }
            if (unchangedNative) {
                const auto it = stripe.views.find(slot);
                if (it != stripe.views.end() && it->second && it->second->cbvSnapshot == preCbv.snapshot) {
                    return DirectCbvSyncStatus::Unchanged;
                }
            }
            try {
                auto view = std::make_shared<NativeView>();
                view->cbvSnapshot = preCbv.snapshot;
                view->key = cbvDesc.BufferLocation;
                displacedView = StoreNativeViewLocked(*matchedHeap, slot, std::move(view));
                matchedHeap->slotQuickKeys_[slot].store(cbvDesc.BufferLocation, std::memory_order_release);
            } catch (const std::bad_alloc&) {
                return DirectCbvSyncStatus::Conflict;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = matchedHeap->CpuAt(slot);
            const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(slot))};
            if (dstStaging.ptr != 0u) {
                device_->CreateConstantBufferView(&cbvDesc, dstStaging);
                device_->CopyDescriptorsSimple(1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            } else {
                device_->CreateConstantBufferView(&cbvDesc, dstVis);
            }
            if (matchedHeap->HasRawTwinStaging() || matchedHeap->HasRawTwinSlot(slot)) {
                WriteRawTwinCbvToHandles(*matchedHeap, &cbvDesc,
                    matchedHeap->RawTwinStagingCpuAt(slot), matchedHeap->RawTwinVisibleCpuAt(slot));
            }
            if (matchedHeap->HasMetaBit(slot) &&
                matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                std::unique_lock heapLock(matchedHeap->heapMutex_);
                matchedHeap->EraseUavShadowAndRefreshMetaLocked(slot);
            }
            matchedHeap->SetEncodedStride(slot, 0u);
            matchedHeap->initialized_[slot].store(Heap::kSlotStateNative, std::memory_order_release);
            matchedHeap->StoreLastSyncedTokenSig(slot, sig);
            matchedHeap->InvalidateWriteMemo(slot);
            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
        }
        displacedView.reset();
        return DirectCbvSyncStatus::Synced;
    };

    const auto publishLease = [&](ComPtr<DynamicTableLease>& lease,
                                  UINT coveredCount = 0u) noexcept -> HRESULT {
        if (lease->HasRetiredUmaBacking()) {
            return recordResolveFailure("lease_uma_backing_retired", HRESULT_FROM_WIN32(ERROR_RETRY));
        }
        const UINT effectiveCount = (coveredCount != 0u) ? coveredCount : lease->Count();
        if (effectiveCount > lease->Count() ||
            !descriptor_bridge_detail::TableResultCovers(
                clampedCount, effectiveCount, outResolvedCount ? requiredSpan : clampedCount)) {
            return recordResolveFailure("lease_partial", E_OUTOFMEMORY);
        }
        if (!lease->rawTwinPublished_) {
            lease->rawTwinPublished_ = true;
            const UINT dynBase = lease->BaseIndex();
            for (UINT rel = 0u; rel < effectiveCount; ++rel) {
                if (IsRelativeSlotHalfView(halfViewRelSlots, rel)) continue;
                publishRawTwinSrvForVisibleSlot(dynBase + rel, index + rel);
            }
        }
        publishTable(lease->BaseIndex(), effectiveCount);
        *outLease = std::move(lease);
        cpuMirrorStats_.resolveDynLease.fetch_add(1ull, std::memory_order_relaxed);
        return S_OK;
    };

    struct RawTwinCandidate {
        UavShadowEntry shadow;
        UINT relativeSlot;
        bool retainShadow;
    };
    // This metadata describes the original raw twin. Half-view reinterpretation
    // can change its byte layout, so it continues to use the usual shadow path.
    const uint8_t tailMask = halfViewRelSlots.empty() ? rawUavDwordMask : uint8_t{0u};
    const auto pushUavShadow = [&](DynamicTableLease& targetLease, UavShadowEntry entry,
                                  bool pushShadowRes, UINT relSlotPlusOne,
                                  std::vector<RawTwinCandidate>* rawTwinCandidates = nullptr) {
        if (rawTwinCandidates && tailMask != 0u && entry.rawTwin && !entry.readOnly &&
            (entry.srcByteOffset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) == 0ull && entry.copyByteSize >= 4ull &&
            (entry.copyByteSize & 3ull) != 0ull && relSlotPlusOne != 0u) {
            const UINT relativeSlot = relSlotPlusOne - 1u;
            const UINT tailDword = static_cast<UINT>((entry.copyByteSize / 4ull) & 7ull);
            if ((tailMask & (1u << tailDword)) == 0u &&
                matchedHeap->HasRawTwinSlot(targetLease.BaseIndex() + relativeSlot)) {
                rawTwinCandidates->push_back({std::move(entry), relativeSlot, pushShadowRes});
                return;
            }
        }
        if (pushShadowRes && entry.shadowResource) targetLease.PushResource(entry.shadowResource.Get());
        if (entry.sourceNativeResource) targetLease.PushResource(entry.sourceNativeResource.Get());
        targetLease.uavShadows_.push_back(std::move(entry));
        if (relSlotPlusOne != 0u) {
            targetLease.maxUavShadowRelSlot_ = (std::max)(targetLease.maxUavShadowRelSlot_, relSlotPlusOne);
        }
    };
    const auto collectRangeMetaIntoLease = [&](UINT startSlot, UINT count, DynamicTableLease& targetLease,
                                               UINT relSlotBasePlusOne = 0u,
                                               std::vector<RawTwinCandidate>* rawTwinCandidates = nullptr) {
        if (!matchedHeap->HasAnyMetaBitInRange(startSlot, count)) return;
        if (matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
            std::shared_lock heapLock(matchedHeap->heapMutex_);
            for (UINT i = 0u; i < count; ++i) {
                const UINT s = startSlot + i;
                if (!matchedHeap->HasMetaBit(s)) continue;
                const UINT relSlotPlusOne = relSlotBasePlusOne != 0u ? relSlotBasePlusOne + i : 0u;
                const auto found = matchedHeap->uavShadowSlots_.find(s);
                if (found != matchedHeap->uavShadowSlots_.end() && found->second.shadowResource) {
                    pushUavShadow(targetLease, found->second, true, relSlotPlusOne, rawTwinCandidates);
                }
                const auto rawFound = matchedHeap->rawTwinShadowSlots_.find(s);
                if (rawFound != matchedHeap->rawTwinShadowSlots_.end() && rawFound->second.shadowResource) {
                    pushUavShadow(targetLease, rawFound->second, true, relSlotPlusOne, rawTwinCandidates);
                }
            }
        }
        if (matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) {
            if (ID3D12Resource* tagBuf = lazyUavTagBufferPtr_.load(std::memory_order_acquire)) {
                targetLease.PushResource(tagBuf);
            }
        }
    };
    const auto snapshotNativeLease = [&](DynamicTableLease& targetLease, std::span<uint32_t> strides,
                                         std::span<std::shared_ptr<const NativeView>> slotViews) {
        const UINT count = static_cast<UINT>(strides.size());
        const UINT dynBase = targetLease.BaseIndex();
        const Span source{matchedHeap, index, count};
        for (UINT attempt = 0u; attempt < 3u; ++attempt) {
            // Materialization may wait for another thread's native commit, so
            // acquire the source stripes only after it has had a chance to run.
            MaterializeRange(*matchedHeap, index, count);
            const ViewRangeLocks viewLocks(source);
            if (HasUnpublishedNativeSlots(source)) continue;

            for (UINT i = 0u; i < count; ++i) {
                const UINT srcSlot = index + i;
                strides[i] = matchedHeap->GetSlotEncodedStride(srcSlot);
                if (matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire) == 0ull) continue;
                const auto& views = matchedHeap->ViewStripe(srcSlot).views;
                if (const auto found = views.find(srcSlot); found != views.end() && found->second) {
                    targetLease.views_.push_back(found->second);
                    targetLease.TrackUmaBacking(found->second->umaBacking);
                    if (!slotViews.empty()) slotViews[i] = found->second;
                }
            }
            collectRangeMetaIntoLease(index, count, targetLease);
            device_->CopyDescriptorsSimple(count,
                {static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase))},
                matchedHeap->CpuAt(index), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dynBase + count - 1u)) {
                device_->CopyDescriptorsSimple(count,
                    matchedHeap->RawTwinVisibleCpuAt(dynBase), matchedHeap->RawTwinStagingCpuAt(index),
                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            return true;
        }
        return false;
    };
    const auto applyNativeHalfView = [&](const NativeView& view, UINT dynSlot,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dstSlot, DynamicTableLease& targetLease,
                                         UINT relSlotPlusOne, UINT& ioStride, auto&& onBeforeWrite,
                                         D3D12_UNORDERED_ACCESS_VIEW_DESC* outUavDesc = nullptr,
                                         D3D12_SHADER_RESOURCE_VIEW_DESC* outSrvDesc = nullptr) -> bool {
        if (!view.resource) return false;
        HalfViewReinterpretInfo halfInfo{};
        ComPtr<ID3D12Resource> rawShadowRes;
        UavShadowEntry rawShadowEntry{};
        if (!view.unordered) {
            D3D12_SHADER_RESOURCE_VIEW_DESC twinSrv = view.srv;
            if (!TryReinterpretBufferSrvForHalfView(twinSrv, &halfInfo)) return false;
            onBeforeWrite();
            device_->CreateShaderResourceView(view.resource.Get(), &twinSrv, dstSlot);
            if (outSrvDesc) *outSrvDesc = twinSrv;
            if (matchedHeap->HasRawTwinSlot(dynSlot)) {
                WriteRawTwinSrvToHandles(*matchedHeap, view.resource.Get(), &twinSrv, {},
                    matchedHeap->RawTwinVisibleCpuAt(dynSlot), &rawShadowRes, &rawShadowEntry);
            }
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC twinUav = view.uav;
            if (!TryReinterpretBufferUavForHalfView(twinUav, &halfInfo)) return false;
            onBeforeWrite();
            device_->CreateUnorderedAccessView(view.resource.Get(), view.counter.Get(), &twinUav, dstSlot);
            if (outUavDesc) *outUavDesc = twinUav;
            if (matchedHeap->HasRawTwinSlot(dynSlot)) {
                WriteRawTwinUavToHandles(*matchedHeap, view.resource.Get(), &twinUav, {},
                    matchedHeap->RawTwinVisibleCpuAt(dynSlot), &rawShadowRes, &rawShadowEntry);
            }
        }
        if (rawShadowRes) targetLease.PushResource(std::move(rawShadowRes));
        if (rawShadowEntry.shadowResource) {
            targetLease.uavShadows_.push_back(std::move(rawShadowEntry));
            if (relSlotPlusOne != 0u) {
                targetLease.maxUavShadowRelSlot_ = (std::max)(targetLease.maxUavShadowRelSlot_, relSlotPlusOne);
            }
        }
        ioStride = halfInfo.encodedStride;
        return true;
    };
    const auto attachLeaseAuxBuffers = [&](DynamicTableLease& targetLease, uint32_t* mapped,
                                           ID3D12Resource* strideRes, uint64_t* mappedVa) noexcept {
        if (mapped) {
            if (!strideRes) strideRes = matchedHeap->liveStrideBuffer_.Get();
            if (strideRes) targetLease.strides_ = strideRes;
        }
        if (mappedVa) {
            if (ID3D12Resource* const vaRes = matchedHeap->liveViewAddressBuffer_.Get()) {
                targetLease.viewAddresses_ = vaRes;
            }
        }
    };

    std::span<const uint32_t> effectiveHalfViewRelSlots = halfViewRelSlots;

    struct BindingPlanCaptureCtx {
        DescriptorBindingPlanCache* cache = nullptr;
        uint32_t scratchTable = UINT32_MAX;
        bool captureRawTwin = false;
        bool captureValid = false;
        bool hasNonZeroStride = false;
        bool hasTitleVa = false;
        uint64_t snapSweepSeq = 0ull;
        uint64_t snapPurgeSeq = 0ull;
        std::array<uint32_t, DescriptorBindingPlanCache::kMaxPlanSlots> strides{};
        std::array<uint64_t, DescriptorBindingPlanCache::kMaxPlanSlots> viewAddrs{};
        std::vector<DescriptorBindingPlanCache::TexUavMark> texUavMarks;
    };

    const auto populateMirroredLease = [&](ComPtr<DynamicTableLease>& lease,
                                           UINT leaseCount,
                                           const CpuMirrorToken* preReadTokens,
                                           UINT preReadCount,
                                           PreRestagedCbvView preRestagedCbvs = {},
                                           UINT pendingPublicationCount = 0u,
                                           BindingPlanCaptureCtx* planCapture = nullptr) noexcept -> HRESULT {
        const UINT dynBase = lease->BaseIndex();
        const auto planWriteNull = [&](UINT relSlot) noexcept {
            if (!planCapture || !planCapture->captureValid ||
                relSlot >= DescriptorBindingPlanCache::kMaxPlanSlots) {
                return;
            }
            if (matchedHeap->nullDescriptor_.ptr != 0u) {
                device_->CopyDescriptorsSimple(
                    1u, planCapture->cache->ScratchCpuAt(planCapture->scratchTable, relSlot),
                    matchedHeap->nullDescriptor_, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            if (planCapture->captureRawTwin) {
                CopyNullRawTwinToHandle(
                    *matchedHeap, planCapture->cache->ScratchRawCpuAt(planCapture->scratchTable, relSlot));
            }
        };
        const auto curMirrorVer = ReadMirrorMetadataVersion();
        const auto curMirrorEpochs = SnapshotMirrorEpochs();
        const ScarlettResourceAddressRegistry* const summaryReg = resourceRegistry_.get();
        const UINT64 snapRegBufEpoch = summaryReg ? summaryReg->BufferMutationEpoch() : 0ull;
        const UINT64 snapRegTexEpoch = summaryReg ? summaryReg->TextureMutationEpoch() : 0ull;
        const bool snapRegQuiescent = (summaryReg != nullptr) && ((snapRegBufEpoch & 1ull) == 0ull);
        const bool snapRegTexQuiescent = (summaryReg == nullptr) || ((snapRegTexEpoch & 1ull) == 0ull);
        std::shared_ptr<d3d12_internal::TableResourceAccessSummary> accessSummary;
        try {
            accessSummary = std::make_shared<d3d12_internal::TableResourceAccessSummary>();
            accessSummary->mirrorDirectVersion = curMirrorVer.mirror;
            accessSummary->mirrorTopologyVersion = curMirrorVer.topology;
            accessSummary->mirrorRecordsVersion = curMirrorVer.records;
            accessSummary->mirrorHistoryVersion = curMirrorVer.history;
            accessSummary->vaInvalidationEpoch = curMirrorEpochs.vaInvalidation;
            accessSummary->recordEvictEpoch = curMirrorEpochs.recordEvict;
            accessSummary->deferredTexEvictEpoch = curMirrorEpochs.deferredTexEvict;
            accessSummary->vaTopologyEpoch = curMirrorEpochs.vaTopology;
            accessSummary->registryBufferIdentity = summaryReg ? summaryReg->RegistryId() : 0ull;
            accessSummary->registryBufferMutationEpoch = snapRegBufEpoch;
            accessSummary->registryTextureMutationEpoch = snapRegTexEpoch;
            accessSummary->coveredSlotCount = leaseCount;
            const auto& sourceCpuRange = matchedHeap->cpuRanges_[0];
            if (matchedHeap->mirrorXboxCpu_ && sourceCpuRange.Valid() &&
                sourceCpuRange.increment >= sizeof(CpuMirrorToken) &&
                index < sourceCpuRange.count && leaseCount <= sourceCpuRange.count - index) {
                accessSummary->sourceTableHandle = titleHandle;
                accessSummary->sourceCpuHandle = sourceCpuRange.At(index);
                accessSummary->sourceHeapGeneration = curMirrorVer.heaps;
                accessSummary->sourceCpuStride = sourceCpuRange.increment;
            }
            accessSummary->requiresRetainingLease = true;
            accessSummary->hasCompleteBufferSrvGuards = true;
            accessSummary->hasCompleteBufferBackingProof = snapRegQuiescent;
            accessSummary->hasCompletePendingVaGuards = true;
            accessSummary->hasCompleteTextureAccess = true;
            if (!snapRegQuiescent && summaryReg != nullptr) {
                accessSummary->hasDynamicOrUnresolvedSlot = true;
            }
        } catch (...) {
            accessSummary.reset();
        }
        const auto addBufferSrvRecordGuard = [&](uint32_t recId, uint32_t kindAndGen) noexcept {
            if (!accessSummary) return;
            if (recId == 0u || kindAndGen == 0u) {
                accessSummary->hasCompleteBufferSrvGuards = false;
                return;
            }
            for (const auto& existing : accessSummary->bufferSrvRecordGuards) {
                if (existing.recordId == recId && existing.kindAndGen == kindAndGen) return;
            }
            try {
                accessSummary->bufferSrvRecordGuards.push_back({recId, kindAndGen});
            } catch (...) {
                accessSummary->hasCompleteBufferSrvGuards = false;
            }
        };
        const auto addPendingVaShardGuard = [&](uint16_t vaShard, uint64_t vaEpoch) noexcept {
            if (!accessSummary) return;
            if (vaEpoch == 0ull || (vaShard >= kPendingRawVaShardCount && vaShard != kPendingRawVaShardZeroVa)) {
                accessSummary->hasCompletePendingVaGuards = false;
                return;
            }
            for (const auto& existing : accessSummary->pendingVaShardGuards) {
                if (existing.vaShard == vaShard) {
                    if (existing.vaEpoch != vaEpoch) {
                        accessSummary->hasCompletePendingVaGuards = false;
                    }
                    return;
                }
            }
            try {
                accessSummary->pendingVaShardGuards.push_back({vaShard, vaEpoch});
            } catch (...) {
                accessSummary->hasCompletePendingVaGuards = false;
            }
        };
        bool capturePendingPublications = pendingPublicationCount != 0u;
        const auto notePendingPublication = [&](const CpuMirrorToken& token, UINT rel,
            ID3D12Resource* resource, uint32_t recordId, uint32_t kindAndGen,
            uint16_t vaShard, uint64_t vaEpoch, uint32_t stride, uint64_t titleVa) noexcept {
            if (!capturePendingPublications) return;
            if (!resource || (token.view.reserved >> 32u) == 0ull ||
                kindAndGen == 0u || vaShard >= kPendingRawVaShardCount || vaEpoch == 0ull) {
                capturePendingPublications = false;
                return;
            }
            try {
                lease->activePendingRawPublications_.push_back({resource, vaEpoch, titleVa, recordId,
                    kindAndGen, stride, vaShard, static_cast<uint16_t>(rel)});
            } catch (const std::bad_alloc&) {
                // This proof is optional. The private lease is still valid for this draw.
                capturePendingPublications = false;
            }
        };
        std::vector<RawTwinCandidate> rawTwinCandidates;
        struct MarkedUavRange {
            ID3D12Resource* res = nullptr;
            UINT64 begin = 0ull;
            UINT64 end = 0ull;
        };
        std::array<MarkedUavRange, 16u> markedUavRanges{};
        uint8_t markedUavRangeCount = 0u;
        const auto markUavRangeDedup = [&](ID3D12Resource* res, UINT64 begin, UINT64 end) noexcept {
            for (uint8_t k = 0u; k < markedUavRangeCount; ++k) {
                if (markedUavRanges[k].res == res &&
                    markedUavRanges[k].begin <= begin &&
                    markedUavRanges[k].end >= end) {
                    return;
                }
            }
            GpuWrittenResourceTracker::Instance().MarkWritten(res, begin, end);
            if (planCapture && planCapture->captureValid) {
                try {
                    planCapture->texUavMarks.push_back({res, begin, end});
                } catch (...) {
                    planCapture->captureValid = false;
                }
            }
            if (markedUavRangeCount < markedUavRanges.size()) {
                markedUavRanges[markedUavRangeCount++] = MarkedUavRange{res, begin, end};
            }
        };
        const UINT64 popStart = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
        UdPopProfCounters popProf{};
        struct UdPopProfGuard {
            bool enabled;
            UINT64 start;
            UINT64& parentPopTicks;
            UdPopProfCounters& prof;
            CpuMirrorStatCounters& stats;
            ~UdPopProfGuard() noexcept
            {
                if (enabled) prof.Flush(stats, static_cast<UINT64>(QpcNow()) - start, parentPopTicks);
            }
        } udPopProfGuard{udProfEnabled, popStart, udPopTotalTicks, popProf, cpuMirrorStats_};
        std::array<CpuMirrorToken, 256u> chunkTokens;
        std::array<uint32_t, 256u> chunkStrides;
        std::array<uint64_t, 256u> chunkViewAddrs;
        uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        uint64_t* mappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
        const ScarlettResourceAddressRegistry* const vaReg = resourceRegistry_.get();
        const ScarlettResourceAddressRegistry* const ovLazyReg =
            vaReg ? vaReg : resourceRegistry_.get();
        OverflowDescriptorCache* ovCache = EnsureOverflowDescriptorCache();
        ID3D12Resource* strideRes = nullptr;
        std::atomic<uint64_t>* const directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
        const UINT directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        try {
            for (UINT chunkBase = 0u; chunkBase < leaseCount; chunkBase += 256u) {
                const UINT chunkLen = (std::min)(256u, leaseCount - chunkBase);
                const CpuMirrorToken* curTokens = nullptr;
                const UINT preReadLen = descriptor_bridge_detail::AvailableTableSpan(
                    chunkBase, chunkLen, preReadCount);
                if (preReadLen == chunkLen) {
                    curTokens = preReadTokens + chunkBase;
                } else {
                    if (preReadLen != 0u) std::copy_n(preReadTokens + chunkBase, preReadLen, chunkTokens.data());
                    if (!ReadCpuMirrorTokenRange(*matchedHeap, index + chunkBase + preReadLen,
                                                 chunkLen - preReadLen, chunkTokens.data() + preReadLen)) {
                        return recordResolveFailure("lease_mirror_unreadable", E_FAIL);
                    }
                    curTokens = chunkTokens.data();
                }
                bool chunkHasNonZeroStride = false;
                bool chunkHasViewAddress = false;
                // Hold stripe locks across a batched CopyDescriptorsSimple run; flush before blocking.
                std::array<std::unique_lock<std::recursive_mutex>, 16u> stagingLocks;
                size_t stagingLockCount = 0u;
                UINT copyRunStartRel = 0u, copyRunLen = 0u;
                UINT64 chunkSrvHits = 0ull, chunkUavHits = 0ull, chunkLazyHits = 0ull;
                const auto flushCopyRun = [&]() noexcept {
                    if (copyRunLen > 0u) {
                        const UINT64 t0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                        ++popProf.copyRuns;
                        const UINT dstSlot = dynBase + copyRunStartRel;
                        device_->CopyDescriptorsSimple(
                            copyRunLen, {static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dstSlot))},
                            matchedHeap->CpuAt(index + copyRunStartRel),
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        if (planCapture && planCapture->captureValid &&
                            copyRunStartRel + copyRunLen <= DescriptorBindingPlanCache::kMaxPlanSlots) {
                            device_->CopyDescriptorsSimple(
                                copyRunLen,
                                planCapture->cache->ScratchCpuAt(planCapture->scratchTable, copyRunStartRel),
                                matchedHeap->CpuAt(index + copyRunStartRel),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                        if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dstSlot)) {
                            const UINT twinEnd = (std::min)(matchedHeap->RawViewsBase(),
                                matchedHeap->VisibleCount() - matchedHeap->RawViewsBase());
                            const UINT twinLen =
                                descriptor_bridge_detail::AvailableTableSpan(dstSlot, copyRunLen, twinEnd);
                            device_->CopyDescriptorsSimple(
                                twinLen,
                                matchedHeap->RawTwinVisibleCpuAt(dstSlot),
                                matchedHeap->RawTwinStagingCpuAt(index + copyRunStartRel),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            if (planCapture && planCapture->captureValid && planCapture->captureRawTwin &&
                                copyRunStartRel + twinLen <= DescriptorBindingPlanCache::kMaxPlanSlots) {
                                device_->CopyDescriptorsSimple(
                                    twinLen,
                                    planCapture->cache->ScratchRawCpuAt(planCapture->scratchTable, copyRunStartRel),
                                    matchedHeap->RawTwinStagingCpuAt(index + copyRunStartRel),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                        }
                        copyRunLen = 0u;
                        if (udProfEnabled) popProf.copyTicks += (static_cast<UINT64>(QpcNow()) - t0);
                    }
                    while (stagingLockCount != 0u) stagingLocks[--stagingLockCount].unlock();
                };
                const auto queueStagingCopy = [&](UINT rIdx) noexcept {
                    if (copyRunLen > 0u && (copyRunStartRel + copyRunLen) == rIdx) {
                        ++copyRunLen;
                    } else {
                        flushCopyRun();
                        copyRunStartRel = rIdx;
                        copyRunLen = 1u;
                    }
                };
                const auto writeNullDynamicSlot = [&](UINT relSlot,
                                                      D3D12_CPU_DESCRIPTOR_HANDLE dstVisHandle) noexcept {
                    if (matchedHeap->nullDescriptor_.ptr != 0u) {
                        device_->CopyDescriptorsSimple(
                            1u, dstVisHandle, matchedHeap->nullDescriptor_,
                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    if (matchedHeap->HasRawTwinSlot(dynBase + relSlot)) {
                        CopyNullRawTwinToHandle(*matchedHeap, matchedHeap->RawTwinVisibleCpuAt(dynBase + relSlot));
                    }
                    planWriteNull(relSlot);
                };
                for (UINT i = 0u; i < chunkLen; ++i) {
                    chunkStrides[i] = 0u;
                    chunkViewAddrs[i] = 0ull;
                    const UINT relIdx = chunkBase + i;
                    const UINT srcSlot = index + relIdx;
                    const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                        static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + relIdx))};
                    const bool isHalfSlot = !effectiveHalfViewRelSlots.empty() &&
                        IsRelativeSlotHalfView(effectiveHalfViewRelSlots, relIdx);
                    if (stagingLockCount != 0u && curTokens[i].magic != kCpuMirrorTokenMagic) flushCopyRun();
                    if (curTokens[i].magic == kCpuMirrorTokenMagic) {
                        const uint8_t tokenKind = UnpackKind(curTokens[i].kindAndGen);
                        const auto isUavKind = [](uint8_t kind) noexcept {
                            return kind == kCpuMirrorKindUav || kind == kCpuMirrorKindLazyUav;
                        };
                        const bool uavToken = isUavKind(tokenKind);
                        const bool knownNonUavToken = tokenKind == kCpuMirrorKindSrv ||
                            tokenKind == kCpuMirrorKindLazySrv || tokenKind == kCpuMirrorKindCbv ||
                            tokenKind == kCpuMirrorKindDeferredUmaTex;
                        const auto noteMissingCoverage = [&]() noexcept {
                            if (!knownNonUavToken) {
                                lease->NoteUnresolvedUavSlot(
                                    {relIdx, "token-placeholder", curTokens[i].kindAndGen, 0u, true, false});
                            }
                        };
                        const bool isPendingRaw = IsPendingRawToken(curTokens[i]);
                        const bool isRequiredBufferSrv = !isPendingRaw && tokenKind == kCpuMirrorKindSrv &&
                            stride_layout::IsBuffer(curTokens[i].view.encodedStride);
                        const bool tokenCanRematerialize = isPendingRaw ||
                            tokenKind == kCpuMirrorKindLazySrv || tokenKind == kCpuMirrorKindLazyUav ||
                            tokenKind == kCpuMirrorKindDeferredUmaTex;
                        const auto noteUnresolvedAccess = [&]() noexcept {
                            if (!accessSummary) return;
                            accessSummary->hasDynamicOrUnresolvedSlot = true;
                            if (tokenKind != kCpuMirrorKindSrv && tokenKind != kCpuMirrorKindLazySrv) {
                                return;
                            }
                            if (isPendingRaw) {
                                uint8_t fastClass = PendingRawHistoryStore::kFastClassUnknown;
                                CpuMirrorToken ready{};
                                if (pendingRawHistory_.TryFastInspectBufferSrv(
                                        curTokens[i].view.reserved, *this, fastClass, ready) &&
                                    fastClass == PendingRawHistoryStore::kFastClassNotBuffer) {
                                    accessSummary->hasPendingRaw = true;
                                    ++accessSummary->pendingRawSlotCount;
                                    accessSummary->hasCompletePendingVaGuards = false;
                                    return;
                                }
                            } else if (const auto record = LookupCpuMirrorViewRecord(curTokens[i])) {
                                const auto dimension = record->srv.ViewDimension;
                                if ((!record->useDefaultDesc && dimension != D3D12_SRV_DIMENSION_UNKNOWN &&
                                     dimension != D3D12_SRV_DIMENSION_BUFFER) ||
                                    (tokenKind == kCpuMirrorKindSrv && !record->resource &&
                                     !record->uavShadow.sourceNativeResource && record->projection.token == 0ull &&
                                     record->umaFallbackBufTitleVa.load(std::memory_order_acquire) == 0ull)) {
                                    return;
                                }
                            }
                            // An unavailable record or cached decode failure can still resolve to a buffer.
                            accessSummary->NoteUnresolvedBufferSrv(relIdx, isPendingRaw
                                ? d3d12_internal::UnresolvedBufferSrvReason::PendingRaw
                                : d3d12_internal::UnresolvedBufferSrvReason::MissingMirrorView);
                        };
                        // Prefer the content-keyed, 2-way, 64-stripe OverflowDescriptorCache for
                        // all non-CBV, non-half-view mirrored tokens so dynamic leases never mutate
                        // direct-visible slots in place or contend on ViewStripe mutexes even when
                        // DirectVisibleCount spans into the title's ring region.
                        const bool useStagingCache = !isHalfSlot && ovCache == nullptr &&
                            (matchedHeap->viewStripes_ && directSigs != nullptr &&
                             srcSlot < directLimit && srcSlot < directSigCount &&
                             tokenKind != kCpuMirrorKindCbv);
                        const uint64_t sig = ComputeCpuMirrorTokenSig(curTokens[i]);
                        if (useStagingCache && sig != 0ull) {
                            const auto stagingMatches = [&]() noexcept {
                                return directSigs[srcSlot].load(std::memory_order_acquire) == sig &&
                                    matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                                        Heap::kSlotStateNative &&
                                    (!isPendingRaw || !matchedHeap->IsPendingRawDirty(srcSlot));
                            };
                            const bool wasAlreadySynced = stagingMatches();
                            bool syncRan = false;
                            if (!wasAlreadySynced) {
                                flushCopyRun();
                                const UINT64 t0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                ++popProf.syncCalls;
                                ++popProf.syncDirCalls;
                                syncRan = SyncDirectMirroredSlot(*matchedHeap, srcSlot, curTokens[i],
                                    sig, 0ull, /*rematerializeIfUninit=*/true);
                                if (udProfEnabled) {
                                    const UINT64 dt = static_cast<UINT64>(QpcNow()) - t0;
                                    popProf.syncTicks += dt;
                                    popProf.syncDirTicks += dt;
                                }
                            }
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            ++popProf.stripeLocks;
                            if (stagingLockCount == stagingLocks.size() ||
                                (copyRunLen != 0u && copyRunStartRel + copyRunLen != relIdx)) {
                                flushCopyRun();
                            }
                            std::unique_lock stripeLock(stripe.mutex, std::defer_lock);
                            if (!stripeLock.try_lock()) {
                                flushCopyRun();
                                stripeLock.lock();
                            }
                            if (stagingMatches()) {
                                const UINT s = matchedHeap->GetSlotEncodedStride(srcSlot);
                                const auto found = stripe.views.find(srcSlot);
                                if (found != stripe.views.end() && found->second != nullptr) {
                                    chunkViewAddrs[i] = ComputeNativeViewTitleVa(*found->second, vaReg);
                                    chunkHasViewAddress = true;
                                    lease->views_.push_back(found->second);
                                    lease->TrackUmaBacking(found->second->umaBacking);
                                    if (planCapture && found->second->umaBacking.begin != 0ull) {
                                        planCapture->captureValid = false;
                                    }
                                    if (found->second->unordered) {
                                        lease->NotePublishedUav(relIdx, found->second->resource.Get(),
                                            found->second->counter.Get(), found->second->uav, s);
                                    }
                                    if (accessSummary) {
                                        const auto& nv = *found->second;
                                        if (isPendingRaw) {
                                            accessSummary->hasPendingRaw = true;
                                            ++accessSummary->pendingRawSlotCount;
                                            accessSummary->hasCompletePendingVaGuards = false;
                                        }
                                        UavShadowEntry emptySh{};
                                        SlotBufferAccessInfo sInfo = nv.unordered
                                            ? BuildSlotBufferAccessFromUav(
                                                  nv.resource.Get(), nv.counter.Get(), nv.uav, emptySh, nv.projection)
                                            : BuildSlotBufferAccessFromSrv(
                                                  nv.resource.Get(), nv.srv, emptySh, nv.projection);
                                        const bool isBufSrv = d3d12_internal::HasResourceAccessFlag(
                                            sInfo.flags, d3d12_internal::ResourceAccessFlags::ReadSrv);
                                        AppendSlotAccessToSummary(
                                            relIdx, sInfo,
                                            summaryReg, snapRegQuiescent, *accessSummary);
                                        if (isBufSrv) {
                                            if (tokenKind == kCpuMirrorKindLazySrv) {
                                                accessSummary->hasLazyBufferSrv = true;
                                                accessSummary->hasCompleteBufferSrvGuards = false;
                                            } else if (!isPendingRaw && tokenKind == kCpuMirrorKindSrv) {
                                                addBufferSrvRecordGuard(curTokens[i].view.recordId, curTokens[i].kindAndGen);
                                            } else {
                                                accessSummary->hasCompleteBufferSrvGuards = false;
                                            }
                                        }
                                    }
                                } else {
                                    if (tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                    noteUnresolvedAccess();
                                }
                                if (found == stripe.views.end() || !found->second ||
                                    (uavToken && !found->second->unordered)) {
                                    noteMissingCoverage();
                                }
                                if (matchedHeap->HasMetaBit(srcSlot) &&
                                    matchedHeap->uavShadowCount_.load(std::memory_order_acquire) != 0u) {
                                    std::shared_lock heapLock(matchedHeap->heapMutex_);
                                    const auto uavFound = matchedHeap->uavShadowSlots_.find(srcSlot);
                                    if (uavFound != matchedHeap->uavShadowSlots_.end() &&
                                        uavFound->second.shadowResource) {
                                        pushUavShadow(*lease.Get(), uavFound->second, true, relIdx + 1u, &rawTwinCandidates);
                                    }
                                    const auto rawFound = matchedHeap->rawTwinShadowSlots_.find(srcSlot);
                                    if (rawFound != matchedHeap->rawTwinShadowSlots_.end() &&
                                        rawFound->second.shadowResource) {
                                        pushUavShadow(*lease.Get(), rawFound->second, true, relIdx + 1u, &rawTwinCandidates);
                                    }
                                }
                                chunkStrides[i] = s;
                                if (s != 0u) chunkHasNonZeroStride = true;
                                queueStagingCopy(relIdx);
                                stagingLocks[stagingLockCount++] = std::move(stripeLock);
                                if (tokenKind == kCpuMirrorKindDeferredUmaTex) {
                                    lease->hasDeferredUmaTex_ = true;
                                } else if (tokenKind == kCpuMirrorKindLazySrv || tokenKind == kCpuMirrorKindLazyUav) {
                                    lease->hasLazySlot_ = true;
                                }
                                if (wasAlreadySynced) {
                                    if (tokenKind == kCpuMirrorKindSrv) ++chunkSrvHits;
                                    else if (tokenKind == kCpuMirrorKindUav) ++chunkUavHits;
                                    else if (tokenKind == kCpuMirrorKindLazySrv ||
                                             tokenKind == kCpuMirrorKindLazyUav ||
                                             tokenKind == kCpuMirrorKindDeferredUmaTex) ++chunkLazyHits;
                                }
                                continue;
                            }
                            // SyncDirectMirroredSlot already resolved and recorded a verified failure
                            // for this exact token at the current epoch; do not fall through and
                            // re-run MaterializeCpuMirrorTokenIntoSlot / ResolvePendingRawToken twice.
                            if (syncRan &&
                                directSigs[srcSlot].load(std::memory_order_acquire) == ComputeFailedTokenSig(sig)) {
                                stripeLock.unlock();
                                if (isRequiredBufferSrv) {
                                    return recordBufferSrvFailure(relIdx, srcSlot, curTokens[i], {"staging-token-failed"});
                                }
                                if (tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                noteUnresolvedAccess();
                                if (planCapture) planCapture->captureValid = false;
                                noteMissingCoverage();
                                chunkViewAddrs[i] = 0ull;
                                writeNullDynamicSlot(relIdx, dstVis);
                                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                continue;
                            }
                        }
                        flushCopyRun();
                        const bool useOverflowCache = !isHalfSlot && tokenKind != kCpuMirrorKindCbv;
                        bool ovKeyValid = false;
                        uint64_t ovKey0 = 0ull, ovKey1 = 0ull, ovPreTag = 0ull;
                        uint32_t ovSetIdx = 0u, ovStripeIdx = 0u, ovBaseSlot = 0u;
                        const bool needRawTwin = matchedHeap->HasRawTwinSlot(dynBase + relIdx);
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis = needRawTwin
                            ? matchedHeap->RawTwinVisibleCpuAt(dynBase + relIdx) : D3D12_CPU_DESCRIPTOR_HANDLE{};
                        if (useOverflowCache) {
                            if (isPendingRaw) {
                                const uint32_t cid = static_cast<uint32_t>(curTokens[i].view.reserved >> 32u);
                                if (cid != 0u) {
                                    ovKey0 = (uint64_t{1} << 63u) |
                                        (uint64_t{tokenKind == kCpuMirrorKindLazyUav ? 1u : 0u} << 62u) |
                                        uint64_t{cid};
                                    ovKey1 = curTokens[i].view.contentHash;
                                    ovKeyValid = true;
                                }
                            } else if (UnpackGen(curTokens[i].kindAndGen) != 0u) {
                                ovKey0 = (uint64_t{curTokens[i].view.recordId} << 32u) |
                                    uint64_t{curTokens[i].kindAndGen};
                                ovKey1 = curTokens[i].view.contentHash;
                                ovKeyValid = true;
                            }
                            if (ovKeyValid) {
                                ovPreTag = SplitMix64(ovKey0 ^ SplitMix64(ovKey1));
                                if (ovPreTag == 0ull) ovPreTag = 1ull;
                                ovSetIdx = static_cast<uint32_t>(ovPreTag) &
                                    (OverflowDescriptorCache::kSetCount - 1u);
                                ovStripeIdx = OverflowDescriptorCache::StripeForSet(ovSetIdx);
                                ovBaseSlot = ovSetIdx * OverflowDescriptorCache::kWays;
                                if (!ovCache) ovCache = EnsureOverflowDescriptorCache();
                            }
                        }
                        if (ovKeyValid && ovCache != nullptr) {
                            uint32_t tagMask = 0u;
                            for (uint32_t w = 0u; w < OverflowDescriptorCache::kWays; ++w) {
                                if (ovCache->preTags[ovBaseSlot + w].load(std::memory_order_acquire) == ovPreTag) {
                                    tagMask |= (1u << w);
                                }
                            }
                            if (tagMask != 0u) {
                                bool ovHit = false;
                                bool ovHitFailed = false;
                                uint8_t hitFlags = 0u, hitResolvedKind = 0u;
                                uint32_t hitStride = 0u;
                                uint64_t hitTitleVa = 0ull, hitUavBegin = 0ull, hitUavEnd = 0ull;
                                uint32_t hitPendingRecordId = 0u, hitPendingKindAndGen = 0u;
                                uint32_t hitResolvedRecordId = 0u, hitResolvedKindAndGen = 0u;
                                uint16_t hitPendingVaShard = kPendingRawVaShardGlobal;
                                uint64_t hitPendingVaEpoch = 0ull;
                                ID3D12Resource* hitResRaw = nullptr;
                                ID3D12Resource* hitCounterRaw = nullptr;
                                ID3D12Resource* hitExtraRawPtr = nullptr;
                                D3D12_UNORDERED_ACCESS_VIEW_DESC hitUavDesc{};
                                ComPtr<ID3D12Resource> hitRes, hitCounter, hitExtraRaw, hitAccessRes;
                                std::shared_ptr<const std::atomic<bool>> hitRetiredUmaBacking;
                                UavShadowEntry hitShadow{}, hitRawShadow{};
                                SlotBufferAccessInfo hitBufAccess{};
                                const UINT64 tHitLk0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                UINT64 hitCopyDelta = 0ull;
                                {
                                    std::shared_lock<descriptor_bridge_detail::SrwLock> ovReadLock(
                                        ovCache->stripes[ovStripeIdx].lock);
                                    for (uint32_t w = 0u; w < OverflowDescriptorCache::kWays; ++w) {
                                        if ((tagMask & (1u << w)) == 0u) continue;
                                        const uint32_t slotIdx = ovBaseSlot + w;
                                        const auto& e = ovCache->entries[slotIdx];
                                        if ((e.flags & OverflowDescriptorCache::kFlagValid) == 0u ||
                                            e.key0 != ovKey0 || e.key1 != ovKey1) {
                                            continue;
                                        }
                                        if (e.retiredUmaBacking && e.retiredUmaBacking->load(std::memory_order_acquire)) {
                                            continue;
                                        }
                                        if ((e.flags & OverflowDescriptorCache::kFlagFailed) != 0u) {
                                            bool failedCurrent = false;
                                            if (e.invVaShard < kPendingRawVaShardCount) {
                                                failedCurrent = (ReadPendingRawVaEpoch(e.invVaShard) == e.invEpoch &&
                                                                 CurrentNullRetryBucket64() == e.topEpoch);
                                            } else if (e.invVaShard == kPendingRawVaShardZeroVa) {
                                                failedCurrent = (ReadPendingRawVaEpoch(kPendingRawVaShardZeroVa) == e.invEpoch);
                                            } else {
                                                failedCurrent = (vaTopologyEpoch_.load(std::memory_order_acquire) == e.topEpoch &&
                                                                 vaInvalidationEpoch_.load(std::memory_order_acquire) == e.invEpoch);
                                            }
                                            if (failedCurrent) {
                                                ovHit = true;
                                                ovHitFailed = true;
                                                break;
                                            }
                                            continue;
                                        }
                                        if (needRawTwin && (e.flags & OverflowDescriptorCache::kFlagHasRawTwin) == 0u) {
                                            continue;
                                        }
                                        if (mappedVa && (e.flags & OverflowDescriptorCache::kFlagHasTitleVa) == 0u) {
                                            continue;
                                        }
                                        if ((e.flags & (OverflowDescriptorCache::kFlagIsPendingRaw |
                                                        OverflowDescriptorCache::kFlagIsDeferredUmaTex)) != 0u &&
                                            ReadPendingRawVaEpoch(e.invVaShard) != e.invEpoch) {
                                            continue;
                                        }
                                        if ((e.flags & OverflowDescriptorCache::kFlagIsDeferredUmaTex) != 0u &&
                                            deferredTexEvictEpoch_.load(std::memory_order_acquire) != e.texEvictEpoch) {
                                            continue;
                                        }
                                        if ((e.flags & OverflowDescriptorCache::kFlagIsLazyAliasCand) != 0u) {
                                            const uint64_t curAlias = ovLazyReg
                                                ? ovLazyReg->TextureMutationEpoch()
                                                : vaTopologyEpoch_.load(std::memory_order_acquire);
                                            if (curAlias != e.lazyAliasEpoch ||
                                                (ovLazyReg && (curAlias & 1ull) != 0ull)) {
                                                continue;
                                            }
                                        }
                                        const UINT64 tCopy0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                        ++popProf.copyRuns;
                                        device_->CopyDescriptorsSimple(
                                            1u, dstVis, ovCache->SlotCpuAt(slotIdx),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                        if (planCapture && planCapture->captureValid &&
                                            relIdx < DescriptorBindingPlanCache::kMaxPlanSlots) {
                                            device_->CopyDescriptorsSimple(
                                                1u, planCapture->cache->ScratchCpuAt(planCapture->scratchTable, relIdx),
                                                ovCache->SlotCpuAt(slotIdx),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                        }
                                        if (needRawTwin) {
                                            device_->CopyDescriptorsSimple(
                                                1u, dstRawVis, ovCache->SlotRawCpuAt(slotIdx),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                            if (planCapture && planCapture->captureValid && planCapture->captureRawTwin &&
                                                relIdx < DescriptorBindingPlanCache::kMaxPlanSlots) {
                                                device_->CopyDescriptorsSimple(
                                                    1u,
                                                    planCapture->cache->ScratchRawCpuAt(planCapture->scratchTable, relIdx),
                                                    ovCache->SlotRawCpuAt(slotIdx),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                            }
                                        }
                                        if (udProfEnabled) {
                                            hitCopyDelta = static_cast<UINT64>(QpcNow()) - tCopy0;
                                            popProf.copyTicks += hitCopyDelta;
                                        }
                                        hitFlags = e.flags;
                                        hitResolvedKind = e.resolvedKind;
                                        hitStride = e.encodedStride;
                                        hitTitleVa = e.titleVa;
                                        hitUavBegin = e.uavMarkBegin;
                                        hitUavEnd = e.uavMarkEnd;
                                        hitResRaw = e.retainedRes.Get();
                                        hitRetiredUmaBacking = e.retiredUmaBacking;
                                        hitCounterRaw = e.retainedCounter.Get();
                                        const UINT64 tHitBuf0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                        hitBufAccess = e.bufAccess;
                                        if (udProfEnabled) {
                                            popProf.ovHitBufAccessCopyTicks += static_cast<UINT64>(QpcNow()) - tHitBuf0;
                                            ++popProf.ovHitBufAccessCopies;
                                        }
                                        if (hitBufAccess.nativeBuffer && hitBufAccess.nativeBuffer != hitResRaw &&
                                            !lease->HasInlineOrRecentResource(hitBufAccess.nativeBuffer)) {
                                            hitAccessRes = hitBufAccess.nativeBuffer;
                                        }
                                        if (isPendingRaw) {
                                            hitPendingVaShard = e.invVaShard;
                                            hitPendingVaEpoch = e.invEpoch;
                                            hitResolvedRecordId = e.resolvedRecordId;
                                            hitResolvedKindAndGen = e.resolvedKindAndGen;
                                            if (capturePendingPublications) {
                                                hitPendingRecordId = e.pendingPublicationRecordId;
                                                hitPendingKindAndGen = e.pendingPublicationKindAndGen;
                                            }
                                        }
                                        if (isUavKind(hitResolvedKind)) hitUavDesc = e.publishedUavDesc;
                                        hitExtraRawPtr = e.extraRawShadowRes.Get();
                                        // Skip duplicate COM AddRef/Release when this lease already retains
                                        // the same underlying buffer slab (e.g. giant XMem slabs shared across slots).
                                        if (hitResRaw && !lease->HasInlineOrRecentResource(hitResRaw)) {
                                            hitRes = e.retainedRes;
                                        }
                                        if (e.retainedCounter && !lease->HasInlineOrRecentResource(e.retainedCounter.Get())) {
                                            hitCounter = e.retainedCounter;
                                        }
                                        if (hitExtraRawPtr && !lease->HasInlineOrRecentResource(hitExtraRawPtr)) {
                                            hitExtraRaw = e.extraRawShadowRes;
                                        }
                                        if (e.shadowEntry.shadowResource) hitShadow = e.shadowEntry;
                                        if (e.rawTwinShadowEntry.shadowResource) hitRawShadow = e.rawTwinShadowEntry;
                                        ovHit = true;
                                        break;
                                    }
                                }
                                if (udProfEnabled) {
                                    const UINT64 lockElapsed = static_cast<UINT64>(QpcNow()) - tHitLk0;
                                    popProf.xrayHitLockTicks += (lockElapsed > hitCopyDelta) ? (lockElapsed - hitCopyDelta) : 0ull;
                                }
                                if (ovHit) {
                                    ++popProf.xrayOvHits;
                                    const UINT64 tPost0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                    if (ovHitFailed) {
                                        if (tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                        noteUnresolvedAccess();
                                        if (planCapture) planCapture->captureValid = false;
                                        noteMissingCoverage();
                                        chunkViewAddrs[i] = 0ull;
                                        writeNullDynamicSlot(relIdx, dstVis);
                                        cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                        if (udProfEnabled) popProf.xrayHitPostTicks += (static_cast<UINT64>(QpcNow()) - tPost0);
                                        continue;
                                    }
                                    if ((hitFlags & OverflowDescriptorCache::kFlagHasUavWrittenRange) != 0u && hitResRaw) {
                                        // Buffer UAV writes are published at ExecuteCommandLists time
                                        // via lease->PublishedUavBindings() AFTER the batch's UMA
                                        // prologue; only mark non-buffer (texture) UAVs immediately.
                                        const bool isBufferUav =
                                            (hitUavDesc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ||
                                            (hitUavDesc.ViewDimension == D3D12_UAV_DIMENSION_UNKNOWN &&
                                             hitResRaw->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
                                        if (!isBufferUav) {
                                            const UINT64 tMk0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                            markUavRangeDedup(hitResRaw, hitUavBegin, hitUavEnd);
                                            if (udProfEnabled) {
                                                popProf.xrayHitPostMarkTicks += (static_cast<UINT64>(QpcNow()) - tMk0);
                                            }
                                        }
                                    }
                                    if (hitRes) lease->PushResourceUnchecked(std::move(hitRes));
                                    else if (!hitResRaw && tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                    if (hitRetiredUmaBacking) {
                                        lease->TrackUmaBacking({0ull, 0ull, std::move(hitRetiredUmaBacking)});
                                        if (planCapture) planCapture->captureValid = false;
                                    }
                                    if ((hitFlags & OverflowDescriptorCache::kFlagIsDeferredUmaTex) != 0u) {
                                        lease->hasDeferredUmaTex_ = true;
                                    }
                                    if (hitResolvedKind == kCpuMirrorKindLazySrv ||
                                        hitResolvedKind == kCpuMirrorKindLazyUav) {
                                        lease->hasLazySlot_ = true;
                                    }
                                    if (hitCounter) lease->PushResourceUnchecked(std::move(hitCounter));
                                    if (hitExtraRaw) lease->PushResourceUnchecked(std::move(hitExtraRaw));
                                    if (hitAccessRes) lease->PushResourceUnchecked(std::move(hitAccessRes));
                                    if (accessSummary) {
                                        if (isPendingRaw) {
                                            accessSummary->hasPendingRaw = true;
                                            ++accessSummary->pendingRawSlotCount;
                                            addPendingVaShardGuard(hitPendingVaShard, hitPendingVaEpoch);
                                        }
                                        if (hitBufAccess.nativeBuffer != nullptr || hitBufAccess.unresolved != 0u ||
                                            hitBufAccess.isTextureView != 0u) {
                                            AppendSlotAccessToSummary(
                                                relIdx, hitBufAccess,
                                                summaryReg, snapRegQuiescent, *accessSummary);
                                            if (d3d12_internal::HasResourceAccessFlag(
                                                    hitBufAccess.flags, d3d12_internal::ResourceAccessFlags::ReadSrv)) {
                                                if (hitResolvedKind == kCpuMirrorKindLazySrv) {
                                                    accessSummary->hasLazyBufferSrv = true;
                                                    accessSummary->hasCompleteBufferSrvGuards = false;
                                                } else if (isPendingRaw) {
                                                    const uint32_t gRecId = hitPendingRecordId ? hitPendingRecordId : hitResolvedRecordId;
                                                    const uint32_t gKG = hitPendingKindAndGen ? hitPendingKindAndGen : hitResolvedKindAndGen;
                                                    addBufferSrvRecordGuard(gRecId, gKG);
                                                } else if (tokenKind == kCpuMirrorKindSrv) {
                                                    addBufferSrvRecordGuard(curTokens[i].view.recordId, curTokens[i].kindAndGen);
                                                } else {
                                                    accessSummary->hasCompleteBufferSrvGuards = false;
                                                }
                                            }
                                        }
                                    }
                                    if (isPendingRaw) {
                                        notePendingPublication(curTokens[i], relIdx, hitResRaw, hitPendingRecordId,
                                            hitPendingKindAndGen, hitPendingVaShard, hitPendingVaEpoch,
                                            hitStride, hitTitleVa);
                                    }
                                    if (isUavKind(hitResolvedKind)) {
                                        lease->NotePublishedUav(relIdx, hitResRaw, hitCounterRaw, hitUavDesc, hitStride);
                                    } else if (uavToken) {
                                        noteMissingCoverage();
                                    }
                                    if (hitShadow.shadowResource || hitRawShadow.shadowResource) {
                                        const UINT64 tShd0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                        if (hitShadow.shadowResource) {
                                            const bool needPush = hitShadow.shadowResource.Get() != hitResRaw &&
                                                hitShadow.shadowResource.Get() != hitExtraRawPtr;
                                            pushUavShadow(*lease.Get(), std::move(hitShadow), needPush,
                                                relIdx + 1u, &rawTwinCandidates);
                                        }
                                        if (hitRawShadow.shadowResource) {
                                            const bool needPush = hitRawShadow.shadowResource.Get() != hitResRaw &&
                                                hitRawShadow.shadowResource.Get() != hitExtraRawPtr;
                                            pushUavShadow(*lease.Get(), std::move(hitRawShadow), needPush,
                                                relIdx + 1u, &rawTwinCandidates);
                                        }
                                        if (udProfEnabled) {
                                            popProf.xrayHitPostShdTicks += (static_cast<UINT64>(QpcNow()) - tShd0);
                                        }
                                    }
                                    chunkStrides[i] = hitStride;
                                    if (hitStride != 0u) chunkHasNonZeroStride = true;
                                    chunkViewAddrs[i] = hitTitleVa;
                                    chunkHasViewAddress = true;
                                    if (hitResolvedKind == kCpuMirrorKindSrv) ++chunkSrvHits;
                                    else if (hitResolvedKind == kCpuMirrorKindUav) ++chunkUavHits;
                                    else ++chunkLazyHits;
                                    if (udProfEnabled) popProf.xrayHitPostTicks += (static_cast<UINT64>(QpcNow()) - tPost0);
                                    continue;
                                }
                            }
                            if (udProfEnabled) ++popProf.xrayOvMisses;
                        }
                        const PreRestagedCbvSlot* preCbv = tokenKind == kCpuMirrorKindCbv
                            ? preRestagedCbvs.Find(relIdx) : nullptr;
                        if (preCbv != nullptr && preCbv->baseSig == sig) {
                            if (!preCbv->valid) return recordResolveFailure("lease_cbv_snapshot_failed", E_FAIL);
                            const UINT64 t0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                            ++popProf.syncCalls;
                            ++popProf.syncCbvCalls;
                            lease->cbvSnapshots_.push_back(preCbv->snapshot);
                            device_->CreateConstantBufferView(&preCbv->desc, dstVis);
                            if (needRawTwin) {
                                WriteRawTwinCbvToHandles(*matchedHeap, &preCbv->desc, {}, dstRawVis);
                            }
                            planWriteNull(relIdx);
                            if (accessSummary) accessSummary->hasTitleBackedCbv = true;
                            if (udProfEnabled) {
                                const UINT64 dt = static_cast<UINT64>(QpcNow()) - t0;
                                popProf.syncTicks += dt;
                                popProf.syncCbvTicks += dt;
                            }
                            cpuMirrorStats_.cbvMirrored.fetch_add(1ull, std::memory_order_relaxed);
                        } else {
                            const bool canFillOvCache = ovKeyValid && ovCache != nullptr &&
                                (!needRawTwin || ovCache->EnsureRawTwinHeaps(device_.Get()));
                            const uint32_t scratchBit = canFillOvCache ? ovCache->AcquireScratchSlot() : UINT32_MAX;
                            struct ScratchSlotGuard {
                                OverflowDescriptorCache* cache;
                                uint32_t bit;
                                ~ScratchSlotGuard() noexcept {
                                    if (cache && bit != UINT32_MAX) cache->ReleaseScratchSlot(bit);
                                }
                            } scratchGuard{ovCache, scratchBit};
                            uint64_t snapSweepSeq = 0ull, snapPurgeSeq = 0ull;
                            bool sweepWasIdle = false;
                            uint64_t snapInvEpoch = 0ull, snapTopEpoch = 0ull;
                            uint64_t snapTexEvictEpoch = 0ull, snapLazyAliasEpoch = 0ull;
                            if (scratchBit != UINT32_MAX) {
                                snapSweepSeq = ovCache->sweepSeq.load(std::memory_order_seq_cst);
                                snapPurgeSeq = ovCache->purgeSeq.load(std::memory_order_seq_cst);
                                sweepWasIdle = (ovCache->activeSweeps.load(std::memory_order_seq_cst) == 0u);
                                snapInvEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
                                snapTopEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
                                snapTexEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
                                snapLazyAliasEpoch = ovLazyReg ? ovLazyReg->TextureMutationEpoch() : snapTopEpoch;
                            }
                            const UINT64 t0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                            ++popProf.syncCalls;
                            ++(tokenKind == kCpuMirrorKindCbv ? popProf.syncCbvCalls : popProf.syncMatCalls);
                            ComPtr<ID3D12Resource> retainedRes, retainedCounter, extraRawShadowRes;
                            CbvSnapshotPtr cbvSnapshot;
                            uint32_t encodedStride = 0u;
                            UavShadowEntry shadowEntry{};
                            UavShadowEntry rawTwinShadowEntry{};
                            OverflowMatMeta ovMatMeta{};
                            D3D12_SHADER_RESOURCE_VIEW_DESC publishedSrvDesc{};
                            D3D12_UNORDERED_ACCESS_VIEW_DESC publishedUavDesc{};
                            BufferViewProjection publishedProjection{};
                            const Heap* rawTwinHeap = needRawTwin ? matchedHeap : nullptr;
                            const bool directPlanScratch =
                                (scratchBit == UINT32_MAX) && planCapture && planCapture->captureValid &&
                                tokenKind != kCpuMirrorKindCbv &&
                                relIdx < DescriptorBindingPlanCache::kMaxPlanSlots;
                            const D3D12_CPU_DESCRIPTOR_HANDLE dstStagingScr = (scratchBit != UINT32_MAX)
                                ? ovCache->ScratchCpuAt(scratchBit)
                                : (directPlanScratch
                                       ? planCapture->cache->ScratchCpuAt(planCapture->scratchTable, relIdx)
                                       : D3D12_CPU_DESCRIPTOR_HANDLE{});
                            const D3D12_CPU_DESCRIPTOR_HANDLE dstRawStagingScr = (needRawTwin && scratchBit != UINT32_MAX)
                                ? ovCache->ScratchRawCpuAt(scratchBit)
                                : ((directPlanScratch && planCapture->captureRawTwin)
                                       ? planCapture->cache->ScratchRawCpuAt(planCapture->scratchTable, relIdx)
                                       : D3D12_CPU_DESCRIPTOR_HANDLE{});
                            const bool matOk = MaterializeCpuMirrorTokenIntoSlot(
                                curTokens[i], dstVis, dstStagingScr,
                                retainedRes, retainedCounter, encodedStride, &shadowEntry,
                                (!uavToken && tokenKind != kCpuMirrorKindCbv) ? &publishedSrvDesc : nullptr,
                                isHalfSlot, rawTwinHeap, dstRawVis, dstRawStagingScr,
                                &extraRawShadowRes, &cbvSnapshot, &chunkViewAddrs[i],
                                &rawTwinShadowEntry, &ovMatMeta,
                                uavToken ? &publishedUavDesc : nullptr, &publishedProjection,
                                /*deferBufferUavMark=*/true);
                            if (udProfEnabled) {
                                const UINT64 dt = static_cast<UINT64>(QpcNow()) - t0;
                                popProf.syncTicks += dt;
                                (tokenKind == kCpuMirrorKindCbv ? popProf.syncCbvTicks : popProf.syncMatTicks) += dt;
                            }
                            if (matOk) {
                                if (tokenKind != kCpuMirrorKindCbv) chunkHasViewAddress = true;
                                lease->TrackUmaBacking(ovMatMeta.umaBacking);
                                if (planCapture && ovMatMeta.umaBacking.begin != 0ull) {
                                    planCapture->captureValid = false;
                                }
                                if (tokenKind == kCpuMirrorKindCbv) {
                                    planWriteNull(relIdx);
                                    if (accessSummary && curTokens[i].cbv.titleAddr != 0ull &&
                                        curTokens[i].cbv.titleSize != 0u) {
                                        accessSummary->hasTitleBackedCbv = true;
                                    }
                                } else if (planCapture && planCapture->captureValid &&
                                           relIdx < DescriptorBindingPlanCache::kMaxPlanSlots &&
                                           !directPlanScratch) {
                                    if (scratchBit != UINT32_MAX) {
                                        device_->CopyDescriptorsSimple(
                                            1u, planCapture->cache->ScratchCpuAt(planCapture->scratchTable, relIdx),
                                            dstStagingScr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                        if (planCapture->captureRawTwin && needRawTwin) {
                                            device_->CopyDescriptorsSimple(
                                                1u, planCapture->cache->ScratchRawCpuAt(planCapture->scratchTable, relIdx),
                                                dstRawStagingScr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                        }
                                    } else {
                                        planCapture->captureValid = false;
                                    }
                                }
                                SlotBufferAccessInfo slotBufAccess{};
                                if (tokenKind != kCpuMirrorKindCbv) {
                                    const uint8_t effKind = ovMatMeta.resolvedKind ? ovMatMeta.resolvedKind : tokenKind;
                                    if (isUavKind(effKind)) {
                                        slotBufAccess = BuildSlotBufferAccessFromUav(
                                            retainedRes.Get(), retainedCounter.Get(), publishedUavDesc,
                                            shadowEntry, publishedProjection);
                                    } else {
                                        // Materialization reports the descriptor actually written,
                                        // including any HalfView reinterpretation and source shadow.
                                        slotBufAccess = BuildSlotBufferAccessFromSrv(
                                            retainedRes.Get(), publishedSrvDesc, shadowEntry,
                                            publishedProjection);
                                        if (effKind == kCpuMirrorKindDeferredUmaTex && ovMatMeta.suppressOverflowCache) {
                                            slotBufAccess.unresolved = 1u;
                                        }
                                    }
                                }
                                if (scratchBit != UINT32_MAX && !ovMatMeta.suppressOverflowCache && sweepWasIdle) {
                                    const uint16_t fillVaShard = ovMatMeta.hasPendingVaEpoch
                                        ? ovMatMeta.pendingVaShard : kPendingRawVaShardGlobal;
                                    const uint64_t fillInvEpoch = ovMatMeta.hasPendingVaEpoch
                                        ? ovMatMeta.pendingVaEpoch : snapInvEpoch;
                                    bool epochsStillValid = true;
                                    if ((isPendingRaw || ovMatMeta.isDeferredUmaTex) &&
                                        ReadPendingRawVaEpoch(fillVaShard) != fillInvEpoch) {
                                        epochsStillValid = false;
                                    }
                                    if (epochsStillValid && ovMatMeta.isDeferredUmaTex &&
                                        deferredTexEvictEpoch_.load(std::memory_order_acquire) != snapTexEvictEpoch) {
                                        epochsStillValid = false;
                                    }
                                    if (epochsStillValid && ovMatMeta.isLazyAliasCandidate) {
                                        const uint64_t curAlias = ovLazyReg
                                            ? ovLazyReg->TextureMutationEpoch()
                                            : vaTopologyEpoch_.load(std::memory_order_acquire);
                                        if (curAlias != snapLazyAliasEpoch ||
                                            (ovLazyReg && (curAlias & 1ull) != 0ull)) {
                                            epochsStillValid = false;
                                        }
                                    }
                                    if (epochsStillValid) {
                                        const ID3D12Resource* newPtrs[7]{};
                                        size_t newPtrCount = 0u;
                                        const ID3D12Resource* const rawNewPtrs[7] = {
                                            retainedRes.Get(),
                                            retainedCounter.Get(),
                                            extraRawShadowRes.Get(),
                                            shadowEntry.shadowResource.Get(),
                                            shadowEntry.sourceNativeResource.Get(),
                                            rawTwinShadowEntry.shadowResource.Get(),
                                            rawTwinShadowEntry.sourceNativeResource.Get()
                                        };
                                        for (const ID3D12Resource* p : rawNewPtrs) {
                                            if (!p) continue;
                                            bool dup = false;
                                            for (size_t j = 0u; j < newPtrCount; ++j) {
                                                if (newPtrs[j] == p) { dup = true; break; }
                                            }
                                            if (!dup) newPtrs[newPtrCount++] = p;
                                        }
                                        const UINT64 tFill0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                        OverflowDescriptorCache::Entry displaced{};
                                        {
                                            auto& stripe = ovCache->stripes[ovStripeIdx];
                                            std::unique_lock<descriptor_bridge_detail::SrwLock> ovWriteLock(stripe.lock);
                                            if (ovCache->activeSweeps.load(std::memory_order_acquire) == 0u &&
                                                ovCache->sweepSeq.load(std::memory_order_acquire) == snapSweepSeq) {
                                                // Step 1 of 2-step linearizable publish: ensure all newPtrs
                                                // bits are set in stripe.bloom (seq_cst on 0->1 transitions)
                                                // BEFORE checking recentPurged (seq_cst).
                                                static_cast<void>(OverflowDescriptorCache::MarkStripeBloomLocked(
                                                    stripe, newPtrs, newPtrCount));
                                                if (ovCache->activeSweeps.load(std::memory_order_seq_cst) != 0u ||
                                                    ovCache->sweepSeq.load(std::memory_order_seq_cst) != snapSweepSeq ||
                                                    ovCache->WasAnyResourcePurgedSince(snapPurgeSeq, newPtrs, newPtrCount)) {
                                                    if (udProfEnabled) ++popProf.xrayOvPurgeAborts;
                                                } else {
                                                    const uint32_t victimWay = OverflowDescriptorCache::SelectVictimWay(
                                                        &ovCache->entries[ovBaseSlot], ovKey0, ovKey1,
                                                        &ovCache->setVictimToggle[ovSetIdx]);
                                                    const uint32_t dstOvSlot = ovBaseSlot + victimWay;
                                                    auto& dstE = ovCache->entries[dstOvSlot];
                                                    const bool wasValid =
                                                        (dstE.flags & OverflowDescriptorCache::kFlagValid) != 0u;
                                                    const bool wasPendingRaw = wasValid &&
                                                        (dstE.flags & OverflowDescriptorCache::kFlagIsPendingRaw) != 0u;
                                                    device_->CopyDescriptorsSimple(
                                                        1u, ovCache->SlotCpuAt(dstOvSlot), dstStagingScr,
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                                    if (needRawTwin) {
                                                        device_->CopyDescriptorsSimple(
                                                            1u, ovCache->SlotRawCpuAt(dstOvSlot), dstRawStagingScr,
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                                    }
                                                    displaced = std::move(dstE);
                                                    if (udProfEnabled) ++popProf.ovEntryMoves;
                                                    dstE = OverflowDescriptorCache::Entry{};
                                                    if (udProfEnabled) ++popProf.ovEntryResets;
                                                    dstE.key0 = ovKey0;
                                                    dstE.key1 = ovKey1;
                                                    dstE.invEpoch = fillInvEpoch;
                                                    dstE.invVaShard = fillVaShard;
                                                    dstE.pendingPublicationRecordId = ovMatMeta.pendingPublicationRecordId;
                                                    dstE.pendingPublicationKindAndGen = ovMatMeta.pendingPublicationKindAndGen;
                                                    dstE.resolvedRecordId = ovMatMeta.resolvedRecordId;
                                                    dstE.resolvedKindAndGen = ovMatMeta.resolvedKindAndGen;
                                                    dstE.retiredUmaBacking = ovMatMeta.umaBacking.retired;
                                                    dstE.texEvictEpoch = snapTexEvictEpoch;
                                                    dstE.topEpoch = snapTopEpoch;
                                                    dstE.lazyAliasEpoch = snapLazyAliasEpoch;
                                                    dstE.titleVa = chunkViewAddrs[i];
                                                    dstE.uavMarkBegin = ovMatMeta.uavMarkBegin;
                                                    dstE.uavMarkEnd = ovMatMeta.uavMarkEnd;
                                                    dstE.encodedStride = encodedStride;
                                                    uint32_t fl = OverflowDescriptorCache::kFlagValid;
                                                    if (isPendingRaw) fl |= OverflowDescriptorCache::kFlagIsPendingRaw;
                                                    if (ovMatMeta.isDeferredUmaTex) fl |= OverflowDescriptorCache::kFlagIsDeferredUmaTex;
                                                    if (ovMatMeta.isLazyAliasCandidate) fl |= OverflowDescriptorCache::kFlagIsLazyAliasCand;
                                                    if (needRawTwin) fl |= OverflowDescriptorCache::kFlagHasRawTwin;
                                                    if (ovMatMeta.hasUavWrittenRange) fl |= OverflowDescriptorCache::kFlagHasUavWrittenRange;
                                                    fl |= OverflowDescriptorCache::kFlagHasTitleVa;
                                                    dstE.flags = static_cast<uint8_t>(fl);
                                                    dstE.resolvedKind = ovMatMeta.resolvedKind ? ovMatMeta.resolvedKind : tokenKind;
                                                    dstE.retainedRes = retainedRes;
                                                    dstE.retainedCounter = retainedCounter;
                                                    dstE.publishedUavDesc = publishedUavDesc;
                                                    dstE.extraRawShadowRes = extraRawShadowRes;
                                                    dstE.shadowEntry = shadowEntry;
                                                    dstE.rawTwinShadowEntry = rawTwinShadowEntry;
                                                    const UINT64 tFillBuf0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                                    dstE.bufAccess = slotBufAccess;
                                                    if (udProfEnabled) {
                                                        popProf.ovFillBufAccessCopyTicks += static_cast<UINT64>(QpcNow()) - tFillBuf0;
                                                        ++popProf.ovFillBufAccessCopies;
                                                    }
                                                    if (!wasValid) {
                                                        stripe.activeCount.store(
                                                            stripe.activeCount.load(std::memory_order_relaxed) + 1u,
                                                            std::memory_order_release);
                                                    }
                                                    if (isPendingRaw && !wasPendingRaw) {
                                                        stripe.pendingRawCount.store(
                                                            stripe.pendingRawCount.load(std::memory_order_relaxed) + 1u,
                                                            std::memory_order_release);
                                                    } else if (!isPendingRaw && wasPendingRaw) {
                                                        const uint32_t prevPr = stripe.pendingRawCount.load(std::memory_order_relaxed);
                                                        if (prevPr > 0u) {
                                                            stripe.pendingRawCount.store(prevPr - 1u, std::memory_order_release);
                                                        }
                                                    }
                                                    ovCache->preTags[dstOvSlot].store(ovPreTag, std::memory_order_release);
                                                }
                                            }
                                        }
                                        const UINT64 tDisp0 = udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull;
                                        if (udProfEnabled) popProf.xrayFillTicks += (tDisp0 - tFill0);
                                        displaced = OverflowDescriptorCache::Entry{};
                                        if (udProfEnabled) popProf.xrayDispTicks += (static_cast<UINT64>(QpcNow()) - tDisp0);
                                        if (udProfEnabled) ++popProf.ovEntryResets;
                                    }
                                }
                                ID3D12Resource* const retainedPtr = retainedRes.Get();
                                ID3D12Resource* const counterPtr = retainedCounter.Get();
                                ID3D12Resource* const extraRawPtr = extraRawShadowRes.Get();
                                if (cbvSnapshot) lease->cbvSnapshots_.push_back(std::move(cbvSnapshot));
                                if (retainedRes) lease->PushResource(std::move(retainedRes));
                                else if (tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                if (ovMatMeta.isDeferredUmaTex) {
                                    lease->hasDeferredUmaTex_ = true;
                                    if (ovMatMeta.suppressOverflowCache) {
                                        // Neutral placeholder fallback: never freeze in active lease reuse.
                                        lease->hasDeferredPlaceholder_ = true;
                                        lease->hasUnresolvedSlot_ = true;
                                    }
                                }
                                if (ovMatMeta.resolvedKind == kCpuMirrorKindLazySrv ||
                                    ovMatMeta.resolvedKind == kCpuMirrorKindLazyUav) {
                                    lease->hasLazySlot_ = true;
                                }
                                if (retainedCounter) lease->PushResource(std::move(retainedCounter));
                                if (slotBufAccess.nativeBuffer && slotBufAccess.nativeBuffer != retainedPtr) {
                                    lease->PushResource(slotBufAccess.nativeBuffer);
                                }
                                if (accessSummary && tokenKind != kCpuMirrorKindCbv) {
                                    if (isPendingRaw) {
                                        accessSummary->hasPendingRaw = true;
                                        ++accessSummary->pendingRawSlotCount;
                                        if (ovMatMeta.hasPendingVaEpoch &&
                                            (ovMatMeta.pendingVaEpochMode == kPendingRawEpochModeShardOk ||
                                             ovMatMeta.pendingVaEpochMode == kPendingRawEpochModeZeroVa)) {
                                            addPendingVaShardGuard(ovMatMeta.pendingVaShard, ovMatMeta.pendingVaEpoch);
                                        } else {
                                            accessSummary->hasCompletePendingVaGuards = false;
                                        }
                                    }
                                    if (slotBufAccess.nativeBuffer != nullptr || slotBufAccess.unresolved != 0u ||
                                        slotBufAccess.isTextureView != 0u) {
                                        AppendSlotAccessToSummary(
                                            relIdx, slotBufAccess,
                                            summaryReg, snapRegQuiescent, *accessSummary);
                                        if (d3d12_internal::HasResourceAccessFlag(
                                                slotBufAccess.flags, d3d12_internal::ResourceAccessFlags::ReadSrv)) {
                                            if (ovMatMeta.resolvedKind == kCpuMirrorKindLazySrv) {
                                                accessSummary->hasLazyBufferSrv = true;
                                                accessSummary->hasCompleteBufferSrvGuards = false;
                                            } else if (isPendingRaw) {
                                                const uint32_t gRecId = ovMatMeta.pendingPublicationRecordId
                                                    ? ovMatMeta.pendingPublicationRecordId : ovMatMeta.resolvedRecordId;
                                                const uint32_t gKG = ovMatMeta.pendingPublicationKindAndGen
                                                    ? ovMatMeta.pendingPublicationKindAndGen : ovMatMeta.resolvedKindAndGen;
                                                addBufferSrvRecordGuard(gRecId, gKG);
                                            } else if (tokenKind == kCpuMirrorKindSrv) {
                                                addBufferSrvRecordGuard(curTokens[i].view.recordId, curTokens[i].kindAndGen);
                                            } else {
                                                accessSummary->hasCompleteBufferSrvGuards = false;
                                            }
                                        }
                                    }
                                }
                                if (isPendingRaw) {
                                    notePendingPublication(curTokens[i], relIdx, retainedPtr,
                                        ovMatMeta.pendingPublicationRecordId, ovMatMeta.pendingPublicationKindAndGen,
                                        ovMatMeta.pendingVaShard, ovMatMeta.pendingVaEpoch,
                                        encodedStride, chunkViewAddrs[i]);
                                }
                                if (uavToken) {
                                    lease->NotePublishedUav(relIdx, retainedPtr, counterPtr, publishedUavDesc, encodedStride);
                                }
                                if (extraRawShadowRes) lease->PushResource(std::move(extraRawShadowRes));
                                if (shadowEntry.shadowResource) {
                                    const bool needPush = shadowEntry.shadowResource.Get() != retainedPtr &&
                                        shadowEntry.shadowResource.Get() != extraRawPtr;
                                    pushUavShadow(*lease.Get(), std::move(shadowEntry), needPush,
                                        relIdx + 1u, &rawTwinCandidates);
                                }
                                if (rawTwinShadowEntry.shadowResource) {
                                    const bool needPush = rawTwinShadowEntry.shadowResource.Get() != retainedPtr &&
                                        rawTwinShadowEntry.shadowResource.Get() != extraRawPtr;
                                    pushUavShadow(*lease.Get(), std::move(rawTwinShadowEntry), needPush,
                                        relIdx + 1u, &rawTwinCandidates);
                                }
                                chunkStrides[i] = encodedStride;
                                if (encodedStride != 0u) chunkHasNonZeroStride = true;
                            } else if (tokenKind == kCpuMirrorKindCbv) {
                                return recordResolveFailure("lease_cbv_materialize_failed", E_FAIL);
                            } else if (isRequiredBufferSrv) {
                                return recordBufferSrvFailure(relIdx, srcSlot, curTokens[i], ovMatMeta.recordFailure);
                            } else {
                                const bool hasFailedShardEpoch = ovMatMeta.hasPendingVaEpoch &&
                                    (ovMatMeta.pendingVaShard < kPendingRawVaShardCount ||
                                     ovMatMeta.pendingVaShard == kPendingRawVaShardZeroVa);
                                const uint16_t failVaShard = hasFailedShardEpoch
                                    ? ovMatMeta.pendingVaShard : kPendingRawVaShardGlobal;
                                const uint64_t failInvEpoch = hasFailedShardEpoch
                                    ? ovMatMeta.pendingVaEpoch : snapInvEpoch;
                                const uint64_t failTopEpoch = (failVaShard < kPendingRawVaShardCount)
                                    ? CurrentNullRetryBucket64() : snapTopEpoch;
                                const bool failEpochsValid = hasFailedShardEpoch
                                    ? (ReadPendingRawVaEpoch(failVaShard) == failInvEpoch)
                                    : (vaTopologyEpoch_.load(std::memory_order_acquire) == snapTopEpoch &&
                                       vaInvalidationEpoch_.load(std::memory_order_acquire) == snapInvEpoch);
                                if (scratchBit != UINT32_MAX && isPendingRaw && sweepWasIdle && failEpochsValid) {
                                    OverflowDescriptorCache::Entry displaced{};
                                    {
                                        auto& stripe = ovCache->stripes[ovStripeIdx];
                                        std::unique_lock<descriptor_bridge_detail::SrwLock> ovWriteLock(stripe.lock);
                                        if (ovCache->activeSweeps.load(std::memory_order_acquire) == 0u &&
                                            ovCache->sweepSeq.load(std::memory_order_acquire) == snapSweepSeq) {
                                            const uint32_t victimWay = OverflowDescriptorCache::SelectVictimWay(
                                                &ovCache->entries[ovBaseSlot], ovKey0, ovKey1,
                                                &ovCache->setVictimToggle[ovSetIdx]);
                                            const uint32_t dstOvSlot = ovBaseSlot + victimWay;
                                            auto& dstE = ovCache->entries[dstOvSlot];
                                            const bool wasValid =
                                                (dstE.flags & OverflowDescriptorCache::kFlagValid) != 0u;
                                            const bool wasPendingRaw = wasValid &&
                                                (dstE.flags & OverflowDescriptorCache::kFlagIsPendingRaw) != 0u;
                                            displaced = std::move(dstE);
                                            if (udProfEnabled) ++popProf.ovEntryMoves;
                                            dstE = OverflowDescriptorCache::Entry{};
                                            if (udProfEnabled) ++popProf.ovEntryResets;
                                            dstE.key0 = ovKey0;
                                            dstE.key1 = ovKey1;
                                            dstE.invEpoch = failInvEpoch;
                                            dstE.invVaShard = failVaShard;
                                            dstE.topEpoch = failTopEpoch;
                                            dstE.flags = static_cast<uint8_t>(
                                                OverflowDescriptorCache::kFlagValid |
                                                OverflowDescriptorCache::kFlagFailed |
                                                OverflowDescriptorCache::kFlagIsPendingRaw);
                                            if (!wasValid) {
                                                stripe.activeCount.store(
                                                    stripe.activeCount.load(std::memory_order_relaxed) + 1u,
                                                    std::memory_order_release);
                                            }
                                            if (!wasPendingRaw) {
                                                stripe.pendingRawCount.store(
                                                    stripe.pendingRawCount.load(std::memory_order_relaxed) + 1u,
                                                    std::memory_order_release);
                                            }
                                            ovCache->preTags[dstOvSlot].store(ovPreTag, std::memory_order_release);
                                        }
                                    }
                                }
                                if (tokenCanRematerialize) lease->hasUnresolvedSlot_ = true;
                                noteUnresolvedAccess();
                                if (planCapture) planCapture->captureValid = false;
                                noteMissingCoverage();
                                chunkViewAddrs[i] = 0ull;
                                writeNullDynamicSlot(relIdx, dstVis);
                                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                            }
                        }
                    } else {
                        flushCopyRun();
                        if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) ==
                            Heap::kSlotStateUninitialized) {
                            writeNullDynamicSlot(relIdx, dstVis);
                            cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                            continue;
                        }
                        if (planCapture) planCapture->captureValid = false;
                        std::shared_ptr<const NativeView> slotNativeView;
                        UINT stride = 0u;
                        bool snapshotReady = false;
                        bool copiedDescriptor = false;
                        UINT copiedSlotState = Heap::kSlotStateUninitialized;
                        for (UINT attempt = 0u; attempt < 3u; ++attempt) {
                            if (matchedHeap->IsPendingRawDirty(srcSlot) || matchedHeap->IsDirty(srcSlot) ||
                                ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                                  matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                                 matchedHeap->HasMetaBit(srcSlot))) {
                                MaterializeRange(*matchedHeap, srcSlot, 1u);
                            }
                            auto& stripe = matchedHeap->ViewStripe(srcSlot);
                            std::lock_guard stripeLock(stripe.mutex);
                            if (matchedHeap->IsPendingRawDirty(srcSlot) || matchedHeap->IsDirty(srcSlot)) continue;
                            snapshotReady = true;
                            copiedSlotState = matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire);
                            if (copiedSlotState == Heap::kSlotStateUninitialized) {
                                writeNullDynamicSlot(relIdx, dstVis);
                                cpuMirrorStats_.nullSlots.fetch_add(1ull, std::memory_order_relaxed);
                                break;
                            }
                            if (const auto found = stripe.views.find(srcSlot);
                                matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire) != 0ull &&
                                found != stripe.views.end() && found->second) {
                                slotNativeView = found->second;
                                lease->views_.push_back(found->second);
                                lease->TrackUmaBacking(found->second->umaBacking);
                            }
                            collectRangeMetaIntoLease(srcSlot, 1u, *lease.Get(), relIdx + 1u, &rawTwinCandidates);
                            stride = matchedHeap->GetSlotEncodedStride(srcSlot);
                            device_->CopyDescriptorsSimple(
                                1u, dstVis, matchedHeap->CpuAt(srcSlot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            copiedDescriptor = true;
                            const UINT dstSlot = dynBase + relIdx;
                            if (matchedHeap->HasRawTwinStaging() && matchedHeap->HasRawTwinSlot(dstSlot)) {
                                device_->CopyDescriptorsSimple(
                                    1u, matchedHeap->RawTwinVisibleCpuAt(dstSlot),
                                    matchedHeap->RawTwinStagingCpuAt(srcSlot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                            break;
                        }
                        if (!snapshotReady) return recordResolveFailure("lease_pending_native", E_PENDING, leaseCount);
                        if (slotNativeView) {
                            chunkViewAddrs[i] = ComputeNativeViewTitleVa(*slotNativeView, vaReg);
                            if (!slotNativeView->cbvSnapshot) chunkHasViewAddress = true;
                            auto publishedUavDesc = slotNativeView->uav;
                            auto publishedSrvDesc = slotNativeView->srv;
                            if (isHalfSlot) {
                                (void)applyNativeHalfView(*slotNativeView, dynBase + relIdx, dstVis, *lease.Get(),
                                    relIdx + 1u, stride, []() noexcept {}, &publishedUavDesc, &publishedSrvDesc);
                            }
                            if (slotNativeView->unordered) {
                                lease->NotePublishedUav(relIdx, slotNativeView->resource.Get(),
                                    slotNativeView->counter.Get(), publishedUavDesc, stride);
                            }
                            if (accessSummary) {
                                UavShadowEntry emptySh{};
                                SlotBufferAccessInfo sInfo = slotNativeView->unordered
                                    ? BuildSlotBufferAccessFromUav(
                                          slotNativeView->resource.Get(), slotNativeView->counter.Get(),
                                          publishedUavDesc, emptySh, slotNativeView->projection)
                                    : BuildSlotBufferAccessFromSrv(
                                          slotNativeView->resource.Get(), publishedSrvDesc, emptySh,
                                          slotNativeView->projection,
                                          isHalfSlot && slotNativeView->viewAddressSource != nullptr);
                                const bool isBufSrv = d3d12_internal::HasResourceAccessFlag(
                                    sInfo.flags, d3d12_internal::ResourceAccessFlags::ReadSrv);
                                AppendSlotAccessToSummary(
                                    relIdx, sInfo,
                                    summaryReg, snapRegQuiescent, *accessSummary);
                                if (isBufSrv) {
                                    accessSummary->hasCompleteBufferSrvGuards = false;
                                }
                            }
                        } else if (copiedDescriptor) {
                            lease->NoteUnresolvedUavSlot(
                                {relIdx, "native-copy-no-view", 0u, copiedSlotState, false, true});
                            if (accessSummary) {
                                accessSummary->NoteUnresolvedBufferSrv(relIdx,
                                    d3d12_internal::UnresolvedBufferSrvReason::MissingNativeView);
                            }
                        }
                        chunkStrides[i] = stride;
                        if (stride != 0u) chunkHasNonZeroStride = true;
                    }
                }
                flushCopyRun();
                if (chunkSrvHits) cpuMirrorStats_.srvMirrored.fetch_add(chunkSrvHits, std::memory_order_relaxed);
                if (chunkUavHits) cpuMirrorStats_.uavMirrored.fetch_add(chunkUavHits, std::memory_order_relaxed);
                if (chunkLazyHits) cpuMirrorStats_.lazyMirrored.fetch_add(chunkLazyHits, std::memory_order_relaxed);
                if (!mapped && chunkHasNonZeroStride) {
                    strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                    mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                    if (!mapped) return recordResolveFailure("lease_stride_buffer_oom", E_OUTOFMEMORY);
                }
                if (mapped && chunkHasNonZeroStride) {
                    lease->hasNonZeroStride_ = true;
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT dstSlot = dynBase + chunkBase + i;
                        if (dstSlot < Heap::kLiveStrideTableDwords) mapped[dstSlot] = chunkStrides[i];
                    }
                }
                // chunkViewAddrs are already computed above; create the VA buffer
                // here so the plan capture and lease writes below reuse them. If
                // creation fails, mappedVa stays null and neither is marked published.
                if (!mappedVa && chunkHasViewAddress) {
                    matchedHeap->AcquireLiveViewAddressBuffer(device_.Get(), resourceRegistry_.get());
                    mappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
                }
                if (planCapture && planCapture->captureValid && chunkBase == 0u &&
                    chunkLen <= DescriptorBindingPlanCache::kMaxPlanSlots) {
                    if (chunkHasNonZeroStride) {
                        planCapture->hasNonZeroStride = true;
                        std::copy_n(chunkStrides.data(), chunkLen, planCapture->strides.data());
                    }
                    if (mappedVa) {
                        planCapture->hasTitleVa = true;
                        std::copy_n(chunkViewAddrs.data(), chunkLen, planCapture->viewAddrs.data());
                    }
                }
                if (mappedVa) {
                    for (UINT i = 0u; i < chunkLen; ++i) {
                        const UINT dstSlot = dynBase + chunkBase + i;
                        if (dstSlot < Heap::kLiveViewAddressEntries) mappedVa[dstSlot] = chunkViewAddrs[i];
                    }
                }
            }
            // All copy runs for this private lease have finished. Verify the
            // primary UAV before replacing its raw twin, and then publish both
            // descriptors and their matching writer bookkeeping together.
            const auto bindings = lease->PublishedUavBindings();
            for (auto& candidate : rawTwinCandidates) {
                auto& shadow = candidate.shadow;
                const auto primary = std::lower_bound(bindings.begin(), bindings.end(), candidate.relativeSlot,
                    [](const auto& binding, UINT slot) noexcept { return binding.slot < slot; });
                ID3D12Resource* const source = shadow.sourceNativeResource.Get();
                if (source && primary != bindings.end() && primary->slot == candidate.relativeSlot &&
                    primary->resource == source && primary->desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
                    const auto nativeDesc = source->GetDesc();
                    const auto offset = shadow.srcByteOffset;
                    const auto bytes = shadow.copyByteSize;
                    if (nativeDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                        (nativeDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u &&
                        offset <= nativeDesc.Width && bytes <= nativeDesc.Width - offset && bytes / 4ull <= UINT_MAX) {
                        auto raw = MakeOffsetZeroRawUavDesc(bytes);
                        raw.Buffer.FirstElement = offset / 4ull;
                        device_->CreateUnorderedAccessView(source, nullptr, &raw,
                            matchedHeap->RawTwinVisibleCpuAt(dynBase + candidate.relativeSlot));
                        if (planCapture && planCapture->captureValid && planCapture->captureRawTwin &&
                            candidate.relativeSlot < DescriptorBindingPlanCache::kMaxPlanSlots) {
                            device_->CreateUnorderedAccessView(source, nullptr, &raw,
                                planCapture->cache->ScratchRawCpuAt(
                                    planCapture->scratchTable, candidate.relativeSlot));
                        }
                        continue;
                    }
                }
                pushUavShadow(*lease.Get(), std::move(shadow), candidate.retainShadow, candidate.relativeSlot + 1u);
            }
        } catch (const std::bad_alloc&) {
            return recordResolveFailure("populate_bad_alloc", E_OUTOFMEMORY);
        }
        // A staging copy, placeholder or mutable view can leave a gap in the proof.
        if (lease->activePendingRawPublications_.size() != pendingPublicationCount) {
            decltype(lease->activePendingRawPublications_){}.swap(lease->activePendingRawPublications_);
        }
        lease->hasPublishedUavBindings_ = true;
        if (accessSummary) {
            const bool regChangedDuringPop =
                (summaryReg != nullptr && summaryReg->BufferMutationEpoch() != snapRegBufEpoch);
            const bool regTexChangedDuringPop =
                (summaryReg != nullptr && summaryReg->TextureMutationEpoch() != snapRegTexEpoch);
            if (lease->HasUnresolvedSlot() || lease->HasDeferredPlaceholder() || regChangedDuringPop) {
                accessSummary->hasDynamicOrUnresolvedSlot = true;
            }
            if (regChangedDuringPop) {
                // Signal P02-B to re-peek via TryPeek*Metadata rather than trusting mid-mutation ResolvedBacking.
                accessSummary->registryBufferMutationEpoch = 0ull;
            }
            accessSummary->hasCompleteTextureAccess &= !accessSummary->hasDynamicOrUnresolvedSlot;
            accessSummary->hasTextureSourceEpochProof =
                snapRegTexQuiescent &&
                !regTexChangedDuringPop &&
                !accessSummary->hasDynamicOrUnresolvedSlot &&
                !lease->HasUnresolvedSlot() &&
                !lease->HasLazySlot() &&
                !lease->HasDeferredUmaTex() &&
                !lease->HasDeferredPlaceholder() &&
                !lease->HasRetiredUmaBacking();
            if (accessSummary->textureEntries.size() > 1u) {
                std::stable_sort(accessSummary->textureEntries.begin(), accessSummary->textureEntries.end(),
                    [](const d3d12_internal::TextureAccessEntry& a,
                       const d3d12_internal::TextureAccessEntry& b) noexcept {
                        return a.slot < b.slot;
                    });
            }
            if (accessSummary->bufferEntries.size() > 1u) {
                std::sort(accessSummary->bufferEntries.begin(), accessSummary->bufferEntries.end(),
                    [](const d3d12_internal::BufferAccessEntry& a,
                       const d3d12_internal::BufferAccessEntry& b) noexcept {
                        if (a.nativeBuffer != b.nativeBuffer) return a.nativeBuffer < b.nativeBuffer;
                        if (a.bindingToken != b.bindingToken) return a.bindingToken < b.bindingToken;
                        if (a.byteOffset != b.byteOffset) return a.byteOffset < b.byteOffset;
                        return a.relativeSlot < b.relativeSlot;
                    });
            }
            accessSummary->summaryId = d3d12_internal::NextTableResourceAccessSummaryId();
            lease->resourceAccessSummary_ = std::move(accessSummary);
            cpuMirrorStats_.accessSummaryBuilt.fetch_add(1ull, std::memory_order_relaxed);
        }
        attachLeaseAuxBuffers(*lease.Get(), mapped, strideRes, mappedVa);
        return publishLease(lease);
    };

    constexpr UINT kSmallMirroredTableMax = 384u;

    const auto tryFastReuseLeaseByMutationGen = [&](
            std::array<PreRestagedCbvSlot, DynamicTableLease::kMaxFastCbvSlots>* outFastPreCbvs = nullptr,
            UINT* outFastPreCbvCount = nullptr,
            CpuMirrorToken* preReadTokenBuf = nullptr,
            UINT preReadTokenCap = 0u,
            bool* outTokensPreRead = nullptr,
            const TableMutationStamp* initialMutStamp = nullptr,
            bool allowPreScannedTokenCmp = false) noexcept -> std::optional<HRESULT> {
        if (outFastPreCbvCount) *outFastPreCbvCount = 0u;
        if (outTokensPreRead) *outTokensPreRead = false;
        if (!outLease || !matchedHeap->dynamicPool_ || !effectiveHalfViewRelSlots.empty() ||
            clampedCount == 0u || clampedCount > kSmallMirroredTableMax ||
            clampedCount > matchedHeap->dynamicPool_->capacity) {
            return std::nullopt;
        }
        auto& pool = *matchedHeap->dynamicPool_;
        auto* const shareTables = pool.ActiveSharePtr();
        if (!shareTables) {
            return std::nullopt;
        }
        struct FastReuseSelfTimer {
            std::atomic<UINT64>* dst = nullptr;
            UINT64 t0 = 0ull;
            ~FastReuseSelfTimer() noexcept {
                if (dst) dst->fetch_add(static_cast<UINT64>(QpcNow()) - t0, std::memory_order_relaxed);
            }
        } selfTimer{udProfEnabled ? &cpuMirrorStats_.fastReuseSelfTicks : nullptr,
                    udProfEnabled ? static_cast<UINT64>(QpcNow()) : 0ull};
        cpuMirrorStats_.fastReuseAttempts.fetch_add(1ull, std::memory_order_relaxed);
        if (reuseOnly) {
            cpuMirrorStats_.fastReuseProbeAttempts.fetch_add(1ull, std::memory_order_relaxed);
        }
        // A caller that already sampled the attempt-start stamp for the same
        // (index, clampedCount) span passes it in; other spans and the
        // post-candidate re-samples below keep their own observations.
        const TableMutationStamp mutBefore = initialMutStamp != nullptr
            ? *initialMutStamp
            : matchedHeap->SnapshotTableMutationStamp(index, clampedCount);
        const uint64_t epoch = DirectMirrorCacheEpoch();
        const uint64_t invEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
        const uint64_t recEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t pendingEvictEpoch = pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t texEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        const uint64_t topEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
        const bool requireViewAddr = (matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire) != nullptr);
        const size_t srcSetIdx =
            static_cast<size_t>(SplitMix64(uint64_t{index})) & (DynamicTablePool::kActiveSrcSets - 1u);
        // Single source for the pre-scanned-span gate: candidate collection
        // (when the caller opted in via allowPreScannedTokenCmp) and the
        // token comparison below must agree on it exactly. A caller span is
        // trusted only with a caller-supplied stamp sampled before that
        // span was scanned; mutBefore below then carries that pre-scan
        // observation through candidate checks to the final revalidation.
        const bool preScannedCmpUsable = initialMutStamp != nullptr &&
            halfViewRelSlots.empty() &&
            preScannedTokens.size() >= clampedCount &&
            matchedHeap->mirrorXboxCpu_ && matchedHeap->cpuRanges_[0].Valid() &&
            index < matchedHeap->cpuRanges_[0].count &&
            clampedCount <= matchedHeap->cpuRanges_[0].count - index;
        const bool tokenCmpBufferOk = preReadTokenBuf != nullptr && clampedCount <= preReadTokenCap;

        struct TokenCmpCandidate {
            ComPtr<DynamicTableLease> lease;
            TableMutationStamp mutStamp{};
            UINT wayCount = 0u;
            UINT pendingRawCount = 0u;
            bool hasNonToken = false;
            bool hasPendingRaw = false;
            bool hasViewRecord = false;
            bool hasDeferredTex = false;
            bool hasLazySlot = false;
            bool hasUnresolved = false;
            bool hasTitleCbv = false;
        };
        std::array<TokenCmpCandidate, DynamicTablePool::kActiveWays> cmpCands{};
        size_t cmpCandCount = 0u;

        ComPtr<DynamicTableLease> existing;
        RangeRoProof matchedRoProof{};
        TableMutationStamp matchedMutStamp = mutBefore;
        UINT matchedWayCount = clampedCount;
        // The pre-scanned span is trusted only against the attempt-start
        // stamp (mutBefore, sampled before the caller's scan); it is
        // re-verified before publication below. Re-sampling here would
        // legitimize writes that landed between the scan and this point,
        // so a mismatch rejects reuse and the caller must fresh-read.
        TableMutationStamp snapshotMutStamp{};
        bool snapshotTokensUsed = false;
        bool matchedTokenCmp = false;
        bool matchedHasNonToken = false;
        bool matchedHasPendingRaw = false;
        bool matchedHasViewRecord = false;
        bool matchedHasDeferredTex = false;
        bool matchedHasLazySlot = false;
        bool matchedHasUnresolved = false;
        bool matchedHasTitleCbv = false;
        UINT matchedPendingRawCount = 0u;
        // Track highest-priority miss reason across same-index ways for P01 diagnostics.
        uint8_t bestMiss = 0u; // 0=noSrcWay, 1=notElig, 2=rangeOrFlags, 3=cbvLim, 4=mutGen, 5=epoch, 6..10=roFail, 11=retired, 12=tokDiff
        const auto noteMiss = [&](uint8_t code) noexcept {
            if (code > bestMiss) bestMiss = code;
        };
        {
            std::shared_lock shareLock(
                shareTables->srcLocks[srcSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
            for (const auto& way : shareTables->srcSets[srcSetIdx]) {
                if (!way.lease || way.keyLo != uint64_t{index}) continue;
                if (!way.fastReuseEligible) { noteMiss(1u); continue; }
                sawWiderSourceLease |= way.count > clampedCount;
                if (way.count != clampedCount || way.maxUavShadowRelSlot > clampedCount ||
                    way.hasHalfView || way.rawUavDwordMask != tailMask ||
                    (requireViewAddr && !way.lease->viewAddresses_)) {
                    noteMiss(2u);
                    continue;
                }
                if (way.hasTitleBackedCbv && !way.lease->fastCbvEligible_) {
                    noteMiss(3u);
                    continue;
                }
                // TokenCmp ways are useless without a readable token source;
                // reject before paying the generation checks below. The
                // no-buffer probe (reuseOnly) lands here in constant time.
                if (way.fastReuseUsesTokenCmp &&
                    (way.lease->activeTokenSnapshot_.size() < clampedCount ||
                     (!tokenCmpBufferOk && !(allowPreScannedTokenCmp && preScannedCmpUsable)))) {
                    cpuMirrorStats_.fastReuseTokenCmpNoBufferRejects.fetch_add(1ull, std::memory_order_relaxed);
                    noteMiss(2u);
                    continue;
                }
                const TableMutationStamp expectedMut = (!way.fastReuseUsesTokenCmp || way.hasNonTokenSlot)
                    ? ((way.count == clampedCount)
                           ? mutBefore
                           : matchedHeap->SnapshotTableMutationStamp(index, way.count))
                    : mutBefore;
                if ((!way.fastReuseUsesTokenCmp || way.hasNonTokenSlot) && way.tableMutGen != expectedMut) {
                    noteMiss(4u);
                    continue;
                }
                if (way.hasNonTokenSlot && way.directMirrorEpoch != epoch) { noteMiss(5u); continue; }
                if (way.hasDeferredUmaTex && (way.texEvictEpoch != texEvictEpoch || way.invalidationEpoch != invEpoch)) {
                    noteMiss(5u);
                    continue;
                }
                if (way.hasUnresolvedSlot &&
                    (way.topologyEpoch != topEpoch || (way.hasLazySlot && way.directMirrorEpoch != epoch))) {
                    noteMiss(5u);
                    continue;
                }
                if (way.hasPendingRaw) {
                    if (way.invalidationEpoch != invEpoch) {
                        if (way.hasDeferredUmaTex || way.hasLazySlot || way.hasUnresolvedSlot ||
                            !AreLeasePendingVaShardsCurrent(*way.lease, way.pendingRawCount)) {
                            noteMiss(5u);
                            continue;
                        }
                        cpuMirrorStats_.shardInvReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    } else if (!way.lease->activePendingRawPublications_.empty() &&
                               !AreLeasePendingVaShardsCurrent(*way.lease, way.pendingRawCount)) {
                        noteMiss(5u);
                        continue;
                    }
                }
                if (way.recordEvictEpoch != recEvictEpoch &&
                    way.lease->verifiedRecordEvictEpoch_.load(std::memory_order_acquire) != recEvictEpoch) {
                    if (way.hasPendingRaw || way.hasViewRecord) { noteMiss(5u); continue; }
                }
                if (way.hasPendingRaw && way.pendingEvictEpoch != pendingEvictEpoch &&
                    way.lease->verifiedPendingEvictEpoch_.load(std::memory_order_acquire) != pendingEvictEpoch) {
                    noteMiss(5u);
                    continue;
                }
                if (way.fastReuseUsesTokenCmp) {
                    if (cmpCandCount < cmpCands.size()) {
                        if (!way.lease->TryAddRef()) { noteMiss(11u); continue; }
                        auto& c = cmpCands[cmpCandCount++];
                        c.lease.Attach(way.lease);
                        c.mutStamp = expectedMut;
                        c.wayCount = way.count;
                        c.pendingRawCount = way.pendingRawCount;
                        c.hasNonToken = way.hasNonTokenSlot;
                        c.hasPendingRaw = way.hasPendingRaw;
                        c.hasViewRecord = way.hasViewRecord;
                        c.hasDeferredTex = way.hasDeferredUmaTex;
                        c.hasLazySlot = way.hasLazySlot;
                        c.hasUnresolved = way.hasUnresolvedSlot;
                        c.hasTitleCbv = way.hasTitleBackedCbv;
                    }
                    continue;
                }
                uint8_t roFailReason = 0u;
                if (!matchedHeap->VerifyRangeRoProof(way.roProof, &roFailReason)) {
                    noteMiss(static_cast<uint8_t>(5u + (roFailReason ? roFailReason : 1u)));
                    continue;
                }
                if (!way.lease->TryAddRef()) { noteMiss(11u); continue; }
                existing.Attach(way.lease);
                matchedRoProof = way.roProof;
                matchedMutStamp = expectedMut;
                matchedWayCount = way.count;
                matchedTokenCmp = false;
                matchedHasNonToken = way.hasNonTokenSlot;
                matchedHasPendingRaw = way.hasPendingRaw;
                matchedHasViewRecord = way.hasViewRecord;
                matchedHasDeferredTex = way.hasDeferredUmaTex;
                matchedHasLazySlot = way.hasLazySlot;
                matchedHasUnresolved = way.hasUnresolvedSlot;
                matchedHasTitleCbv = way.hasTitleBackedCbv;
                matchedPendingRawCount = way.pendingRawCount;
                break;
            }
        }
        if (!existing && cmpCandCount > 0u) {
            // Reuse the caller's already-scanned snapshot only when it fully
            // covers the clamped span. A requested half view may have
            // materialized lazy/RAW slots after that scan, so those attempts
            // keep the fresh read below. Candidate collection above already
            // required either a real preReadTokenBuf with capacity >= the
            // clamped span or the opted-in pre-scanned span as read source.
            const bool usePreScannedTokens = preScannedCmpUsable;
            // Compare directly from the caller's continuous span (coverage
            // validated above); only the fresh-read path fills preReadTokenBuf.
            // outTokensPreRead still means "snapshot ready" in both cases.
            const CpuMirrorToken* cmpTokens = nullptr;
            bool tokensReady = false;
            if (usePreScannedTokens) {
                snapshotMutStamp = mutBefore;
                snapshotTokensUsed = true;
                cmpTokens = preScannedTokens.data();
                tokensReady = true;
            } else if (tokenCmpBufferOk) {
                tokensReady = ReadCpuMirrorTokenRange(*matchedHeap, index, clampedCount, preReadTokenBuf);
                if (tokensReady) cmpTokens = preReadTokenBuf;
            }
            if (tokensReady) {
                if (outTokensPreRead) *outTokensPreRead = true;
                for (size_t ci = 0u; ci < cmpCandCount; ++ci) {
                    auto& c = cmpCands[ci];
                    if (CpuMirrorTokensEqualFast(
                            cmpTokens, c.lease->activeTokenSnapshot_.data(), clampedCount)) {
                        existing = std::move(c.lease);
                        matchedMutStamp = c.mutStamp;
                        matchedWayCount = c.wayCount;
                        matchedTokenCmp = true;
                        matchedHasNonToken = c.hasNonToken;
                        matchedHasPendingRaw = c.hasPendingRaw;
                        matchedHasViewRecord = c.hasViewRecord;
                        matchedHasDeferredTex = c.hasDeferredTex;
                        matchedHasLazySlot = c.hasLazySlot;
                        matchedHasUnresolved = c.hasUnresolved;
                        matchedHasTitleCbv = c.hasTitleCbv;
                        matchedPendingRawCount = c.pendingRawCount;
                        break;
                    }
                }
                if (!existing) {
                    noteMiss(12u);
                }
            }
        }
        const auto recordMissCode = [&](uint8_t code) noexcept {
            switch (code) {
            case 0u: cpuMirrorStats_.fastReuseMissNoSrcWay.fetch_add(1ull, std::memory_order_relaxed); break;
            case 1u: cpuMirrorStats_.fastReuseMissNotEligible.fetch_add(1ull, std::memory_order_relaxed); break;
            case 2u: cpuMirrorStats_.fastReuseMissRangeOrFlags.fetch_add(1ull, std::memory_order_relaxed); break;
            case 3u: cpuMirrorStats_.fastReuseMissHasTitleCbv.fetch_add(1ull, std::memory_order_relaxed); break;
            case 4u: cpuMirrorStats_.fastReuseMissMutGen.fetch_add(1ull, std::memory_order_relaxed); break;
            case 5u: cpuMirrorStats_.fastReuseMissEpoch.fetch_add(1ull, std::memory_order_relaxed); break;
            case 6u: cpuMirrorStats_.fastReuseMissRoUnarmed.fetch_add(1ull, std::memory_order_relaxed); break;
            case 7u: cpuMirrorStats_.fastReuseMissRoGeom.fetch_add(1ull, std::memory_order_relaxed); break;
            case 8u: cpuMirrorStats_.fastReuseMissRoBlockVer.fetch_add(1ull, std::memory_order_relaxed); break;
            case 9u: cpuMirrorStats_.fastReuseMissRoXmem.fetch_add(1ull, std::memory_order_relaxed); break;
            case 10u: cpuMirrorStats_.fastReuseMissRoPageFault.fetch_add(1ull, std::memory_order_relaxed); break;
            case 11u: cpuMirrorStats_.fastReuseMissLeaseRetired.fetch_add(1ull, std::memory_order_relaxed); break;
            case 12u: cpuMirrorStats_.fastReuseMissTokenMismatch.fetch_add(1ull, std::memory_order_relaxed); break;
            default: break;
            }
        };
        if (!existing) {
            recordMissCode(bestMiss);
            return std::nullopt;
        }
        if (matchedHasTitleCbv) {
            bool allCbvsUnchanged = true;
            const uint8_t cbvCnt = existing->fastCbvCount_;
            for (uint8_t c = 0u; c < cbvCnt; ++c) {
                const auto& chk = existing->fastCbvChecks_[c];
                if (chk.relSlot >= clampedCount) continue;
                D3D12_CONSTANT_BUFFER_VIEW_DESC freshDesc{};
                CbvSnapshotPtr freshSnap;
                const bool ok =
                    SUCCEEDED(RestageCbv(chk.titleAddr, chk.titleSize, freshDesc, freshSnap)) &&
                    freshSnap && IsValidCbvDesc(freshDesc);
                if (outFastPreCbvs && outFastPreCbvCount &&
                    *outFastPreCbvCount < DynamicTableLease::kMaxFastCbvSlots) {
                    (*outFastPreCbvs)[(*outFastPreCbvCount)++] = PreRestagedCbvSlot{
                        chk.relSlot, freshDesc, ok, 0ull, chk.baseSig, std::move(freshSnap)};
                }
                if (!ok || freshDesc.BufferLocation != chk.expectedGpuVa ||
                    freshDesc.SizeInBytes != chk.expectedSize) {
                    allCbvsUnchanged = false;
                }
            }
            if (!allCbvsUnchanged) {
                cpuMirrorStats_.fastReuseMissCbvChanged.fetch_add(1ull, std::memory_order_relaxed);
                return std::nullopt;
            }
        }
        uint8_t postRoFail = 0u;
        const bool sourceStillValid = matchedTokenCmp
            ? (snapshotTokensUsed
                ? (matchedHeap->SnapshotTableMutationStamp(index, clampedCount) == snapshotMutStamp)
                : (!matchedHasNonToken || matchedHeap->SnapshotTableMutationStamp(index, matchedWayCount) == matchedMutStamp))
            : (matchedHeap->SnapshotTableMutationStamp(index, matchedWayCount) == matchedMutStamp &&
               matchedHeap->VerifyRangeRoProof(matchedRoProof, &postRoFail));
        // One lazy observation serves both pending-VA conjuncts below; the
        // lambda is invoked only where short-circuit evaluation reaches it.
        bool pendingVaShardsChecked = false;
        bool pendingVaShardsCurrent = false;
        const auto isPendingVaShardsCurrent = [&]() noexcept {
            if (!pendingVaShardsChecked) {
                pendingVaShardsChecked = true;
                pendingVaShardsCurrent =
                    AreLeasePendingVaShardsCurrent(*existing.Get(), matchedPendingRawCount);
            }
            return pendingVaShardsCurrent;
        };
        const bool stillValid =
            sourceStillValid && !existing->HasRetiredUmaBacking() &&
            (!matchedHasNonToken || DirectMirrorCacheEpoch() == epoch) &&
            (!matchedHasDeferredTex || deferredTexEvictEpoch_.load(std::memory_order_acquire) == texEvictEpoch) &&
            (!(matchedHasPendingRaw || matchedHasDeferredTex) ||
             ((vaInvalidationEpoch_.load(std::memory_order_acquire) == invEpoch ||
               (!matchedHasDeferredTex && !matchedHasLazySlot && !matchedHasUnresolved &&
                isPendingVaShardsCurrent())) &&
              (!matchedHasPendingRaw || existing->activePendingRawPublications_.empty() ||
               isPendingVaShardsCurrent()))) &&
            (!(matchedHasViewRecord || matchedHasPendingRaw) ||
             cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == recEvictEpoch) &&
            (!matchedHasPendingRaw ||
             pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire) == pendingEvictEpoch) &&
            (!matchedHasUnresolved ||
             (vaTopologyEpoch_.load(std::memory_order_acquire) == topEpoch &&
              (!matchedHasLazySlot || DirectMirrorCacheEpoch() == epoch)));
        if (!stillValid) {
            if (snapshotTokensUsed && outTokensPreRead &&
                matchedHeap->SnapshotTableMutationStamp(index, clampedCount) != snapshotMutStamp) {
                // The trusted snapshot went stale during comparison; tell
                // the caller to fresh-read instead of reusing the span.
                *outTokensPreRead = false;
            }
            recordMissCode(postRoFail ? static_cast<uint8_t>(5u + postRoFail) : 5u);
            return std::nullopt;
        }
        existing->verifiedDirectMirrorEpoch_.store(epoch, std::memory_order_release);
        pool.activeShareHits.fetch_add(1ull, std::memory_order_relaxed);
        cpuMirrorStats_.srvTableReuseCandidates.fetch_add(1ull, std::memory_order_relaxed);
        cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
        cpuMirrorStats_.tableMutGenReuseHits.fetch_add(1ull, std::memory_order_relaxed);
        if (matchedTokenCmp) {
            cpuMirrorStats_.fastReuseTokenCmpHits.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (reuseOnly && !matchedTokenCmp) {
            cpuMirrorStats_.fastReuseProbeRoHits.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (matchedHasTitleCbv) {
            cpuMirrorStats_.fastReuseCbvHits.fetch_add(1ull, std::memory_order_relaxed);
        }
        if (existing->ResourceAccessSummary()) {
            cpuMirrorStats_.accessSummaryReused.fetch_add(1ull, std::memory_order_relaxed);
        }
        return publishLease(existing, clampedCount);
    };

    // reuseOnly: reuse an existing lease or report a miss; never fall
    // through to materialization, staging, or allocation below. A retired
    // backing (ERROR_RETRY from publishLease) is also a miss so the caller
    // can take the full resolve path, which publishes a fresh lease.
    if (reuseOnly) {
        if (const auto reuseHr = tryFastReuseLeaseByMutationGen()) {
            return *reuseHr == HRESULT_FROM_WIN32(ERROR_RETRY)
                ? DXGI_ERROR_NOT_FOUND
                : *reuseHr;
        }
        return DXGI_ERROR_NOT_FOUND;
    }

    const auto resolveSmallMirroredLease = [&](const CpuMirrorToken* tokens,
                                                const PreRestagedCbvSlot* preCbvs,
                                                UINT preCbvCount,
                                                const char* failureReason,
                                                const TableMutationStamp* preReadMutStamp = nullptr,
                                                const RangeRoProof* preReadRoProof = nullptr) noexcept -> HRESULT {
        if (!outLease || !matchedHeap->dynamicPool_) {
            return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        }
        auto& pool = *matchedHeap->dynamicPool_;
        const uint64_t epoch = DirectMirrorCacheEpoch();
        const uint64_t invEpoch = vaInvalidationEpoch_.load(std::memory_order_acquire);
        const uint64_t recEvictEpoch = cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t pendingEvictEpoch = pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire);
        const uint64_t texEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
        const uint64_t topEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);

        // Zero-pin weak active-lease sharing deduplicates live tables without pinning pool slots.
        std::array<DynamicTablePool::ActiveSlotKey, kSmallMirroredTableMax> slotKeys;
        InPlaceSlotArray<PreRestagedCbvSlot, 64u> localPreCbvs;
        if (preCbvs && preCbvCount > 0u) {
            const UINT copyCount = (std::min)(preCbvCount, localPreCbvs.capacity());
            for (UINT p = 0u; p < copyCount; ++p) {
                localPreCbvs.emplace_back(preCbvs[p]);
            }
        }
        std::atomic<uint64_t>* directSigs = nullptr;
        UINT directSigCount = 0u;
        bool directSigsLoaded = false;
        bool hasNonTokenSlot = false, hasViewRecord = false, hasPendingRaw = false;
        bool hasLazySlot = false, hasDeferredUmaTex = false, hasTitleBackedCbv = false;
        bool hasCbv = false;
        UINT pendingRawCount = 0u;
        uint64_t cbvSlotMask = 0ull;
        std::array<DynamicTableLease::FastCbvCheck, DynamicTableLease::kMaxFastCbvSlots> fastCbvChecks{};
        uint8_t fastCbvCount = 0u;
        bool fastCbvOverflow = false;
        bool shareable = (clampedCount != 0u && clampedCount <= slotKeys.size());
        const auto epochsCurrent = [&]() noexcept -> bool {
            return (!hasNonTokenSlot || DirectMirrorCacheEpoch() == epoch) &&
                (!(hasPendingRaw || hasDeferredUmaTex) ||
                 vaInvalidationEpoch_.load(std::memory_order_acquire) == invEpoch) &&
                (!(hasViewRecord || hasPendingRaw) ||
                 cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == recEvictEpoch) &&
                (!hasPendingRaw ||
                 pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire) == pendingEvictEpoch) &&
                (!hasDeferredUmaTex || deferredTexEvictEpoch_.load(std::memory_order_acquire) == texEvictEpoch);
        };
        enum class ShareEpochState { Stale, Current, CheckRecords, CheckPendingPublications };
        const auto checkWayEpochs = [&](const DynamicTablePool::ActiveTableWay& way) noexcept {
            if (way.hasNonTokenSlot && way.directMirrorEpoch != epoch) return ShareEpochState::Stale;
            if (way.hasDeferredUmaTex && (way.texEvictEpoch != texEvictEpoch || way.invalidationEpoch != invEpoch)) {
                return ShareEpochState::Stale;
            }
            if (way.hasUnresolvedSlot &&
                (way.topologyEpoch != topEpoch || (way.hasLazySlot && way.directMirrorEpoch != epoch))) {
                return ShareEpochState::Stale;
            }
            if (way.hasPendingRaw) {
                if (way.invalidationEpoch != invEpoch) {
                    if (way.hasDeferredUmaTex || way.hasLazySlot || way.hasUnresolvedSlot ||
                        !AreLeasePendingVaShardsCurrent(*way.lease, way.pendingRawCount)) {
                        return ShareEpochState::Stale;
                    }
                    cpuMirrorStats_.shardInvReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                } else if (!way.lease->activePendingRawPublications_.empty() &&
                           !AreLeasePendingVaShardsCurrent(*way.lease, way.pendingRawCount)) {
                    return ShareEpochState::Stale;
                }
            }
            const bool recCurrent =
                (way.recordEvictEpoch == recEvictEpoch ||
                 way.lease->verifiedRecordEvictEpoch_.load(std::memory_order_acquire) == recEvictEpoch);
            const bool pendCurrent = !way.hasPendingRaw ||
                way.pendingEvictEpoch == pendingEvictEpoch ||
                way.lease->verifiedPendingEvictEpoch_.load(std::memory_order_acquire) == pendingEvictEpoch;
            if (recCurrent && pendCurrent) {
                return ShareEpochState::Current;
            }
            if (way.hasPendingRaw) {
                return way.count >= clampedCount ? ShareEpochState::CheckPendingPublications : ShareEpochState::Stale;
            }
            return way.hasViewRecord ? ShareEpochState::CheckRecords : ShareEpochState::Current;
        };
        const auto wayNeedsReplacement = [&](const DynamicTablePool::ActiveTableWay& way) noexcept {
            const auto state = checkWayEpochs(way);
            return state == ShareEpochState::Stale || state == ShareEpochState::CheckPendingPublications;
        };
        if (shareable) {
            for (UINT i = 0u; i < clampedCount; ++i) {
                const uint64_t halfKeyBit = (!effectiveHalfViewRelSlots.empty() &&
                     IsRelativeSlotHalfView(effectiveHalfViewRelSlots, i)) ? (1ull << 55u) : 0ull;
                const auto& token = tokens[i];
                const UINT srcSlot = index + i;
                if (token.magic != kCpuMirrorTokenMagic) {
                    if (matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) == 0u) {
                        slotKeys[i] = DynamicTablePool::ActiveSlotKey{0ull, 0ull, halfKeyBit};
                        continue;
                    }
                    if (matchedHeap->IsDirty(srcSlot) ||
                        ((matchedHeap->lazySrvCount_.load(std::memory_order_acquire) != 0u ||
                          matchedHeap->lazyUavCount_.load(std::memory_order_acquire) != 0u) &&
                         matchedHeap->HasMetaBit(srcSlot))) {
                        pool.shareDiag_.notShareNonTok.fetch_add(1ull, std::memory_order_relaxed);
                        shareable = false;
                        break;
                    }
                    hasNonTokenSlot = true;
                    if (!directSigsLoaded) {
                        directSigs = matchedHeap->EnsureLastSyncedTokenSigs();
                        directSigCount = directSigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
                        directSigsLoaded = true;
                    }
                    const uint64_t qk = matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire);
                    const uint64_t ds = (directSigs && srcSlot < directSigCount)
                        ? directSigs[srcSlot].load(std::memory_order_acquire) : 0ull;
                    slotKeys[i] = {(uint64_t{srcSlot} << 32u) | uint64_t{matchedHeap->GetSlotEncodedStride(srcSlot)},
                                   qk ^ SplitMix64(ds), (1ull << 56u) | halfKeyBit};
                    continue;
                }
                const uint8_t kind = UnpackKind(token.kindAndGen);
                if (kind == kCpuMirrorKindCbv) {
                    hasCbv = true;
                    const uint32_t gen = UnpackGen(token.kindAndGen);
                    if (gen == 0u || gen != CbvTokenCheck(token)) {
                        pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                        shareable = false;
                        break;
                    }
                    D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDesc{};
                    if (token.cbv.titleAddr != 0ull && token.cbv.titleSize != 0u) {
                        hasTitleBackedCbv = true;
                        const uint64_t baseSig = ComputeCpuMirrorTokenSig(token);
                        const PreRestagedCbvSlot* pre = PreRestagedCbvView(localPreCbvs).Find(i);
                        if (pre && pre->baseSig == baseSig) {
                            if (!pre->valid) {
                                pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                                shareable = false;
                                break;
                            }
                            cbvDesc = pre->desc;
                        } else if (localPreCbvs.size() < localPreCbvs.capacity()) {
                            CbvSnapshotPtr snapshot;
                            const bool ok =
                                SUCCEEDED(RestageCbv(token.cbv.titleAddr, token.cbv.titleSize, cbvDesc, snapshot)) &&
                                snapshot && IsValidCbvDesc(cbvDesc);
                            const uint64_t fullSig = ok ? ComputeCbvStateSig(token, cbvDesc) : 0ull;
                            localPreCbvs.emplace_back(PreRestagedCbvSlot{
                                i, cbvDesc, ok, fullSig, baseSig, std::move(snapshot)});
                            if (!ok) {
                                pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                                shareable = false;
                                break;
                            }
                        } else {
                            pool.shareDiag_.notShareCbvLim.fetch_add(1ull, std::memory_order_relaxed);
                            shareable = false;
                            break;
                        }
                        if (fastCbvCount < DynamicTableLease::kMaxFastCbvSlots) {
                            fastCbvChecks[fastCbvCount++] = DynamicTableLease::FastCbvCheck{
                                i, token.cbv.titleAddr, baseSig, token.cbv.titleSize,
                                cbvDesc.BufferLocation, cbvDesc.SizeInBytes};
                        } else {
                            fastCbvOverflow = true;
                        }
                    } else {
                        cbvDesc = {token.cbv.gpuVa, token.cbv.alignedSize};
                        if (!IsValidCbvDesc(cbvDesc)) {
                            pool.shareDiag_.notShareCbvFail.fetch_add(1ull, std::memory_order_relaxed);
                            shareable = false;
                            break;
                        }
                    }
                    if (i < DescriptorBindingPlanCache::kMaxPlanSlots) {
                        cbvSlotMask |= (uint64_t{1} << i);
                    }
                    slotKeys[i] = {uint64_t{cbvDesc.SizeInBytes}, cbvDesc.BufferLocation, (2ull << 56u) | halfKeyBit};
                    continue;
                }
                const bool slotPendingRaw = IsPendingRawToken(token);
                if (slotPendingRaw) {
                    hasPendingRaw = true;
                    ++pendingRawCount;
                    const uint32_t cid = static_cast<uint32_t>(token.view.reserved >> 32u);
                    if (cid != 0u) {
                        slotKeys[i] = {(uint64_t{cid} << 32u) | uint64_t{token.kindAndGen},
                                       token.view.contentHash,
                                       (4ull << 56u) | halfKeyBit};
                    } else {
                        slotKeys[i] = {(uint64_t{token.view.recordId} << 32u) | uint64_t{token.kindAndGen},
                                       token.view.contentHash ^ SplitMix64(token.view.reserved),
                                       (4ull << 56u) | halfKeyBit | uint64_t{token.view.encodedStride}};
                    }
                } else {
                    hasViewRecord = true;
                    hasDeferredUmaTex |= (kind == kCpuMirrorKindDeferredUmaTex);
                    hasLazySlot |= (kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav);
                    slotKeys[i] = {(uint64_t{token.view.recordId} << 32u) | uint64_t{token.kindAndGen},
                                   token.view.contentHash,
                                   (3ull << 56u) | halfKeyBit | uint64_t{token.view.encodedStride}};
                }
            }
            if (shareable && !epochsCurrent()) {
                pool.shareDiag_.notShareEpoch.fetch_add(1ull, std::memory_order_relaxed);
                shareable = false;
            }
        }
        // Include the proof in every slot so prefix and content sharing both
        // preserve the raw twin selected by the recording that created it.
        if (shareable && tailMask != 0u) {
            for (UINT i = 0u; i < clampedCount; ++i) slotKeys[i].w2 |= uint64_t{tailMask} << 40u;
        }
        bool hasContentDigest = false;
        uint64_t digestLo = 0ull, digestHi = 0ull;
        size_t srcSetIdx = 0u, contentSetIdx = 0u;
        const auto ensureContentDigest = [&]() noexcept {
            if (hasContentDigest) return;
            hasContentDigest = true;
            digestLo = SplitMix64(uint64_t{clampedCount} ^ 0x243F6A8885A308D3ull);
            digestHi = SplitMix64(uint64_t{clampedCount} ^ 0x13198A2E03707344ull);
            for (UINT i = 0u; i < clampedCount; ++i) {
                const auto& k = slotKeys[i];
                digestLo = SplitMix64(digestLo ^ k.w0);
                digestHi = SplitMix64(digestHi ^ (k.w1 ^ (uint64_t{i} << 48u)));
                digestLo = SplitMix64(digestLo ^ k.w2);
                digestHi = SplitMix64(digestHi ^ std::rotl(k.w0 ^ k.w2, 23));
            }
            contentSetIdx = static_cast<size_t>(digestLo ^ (digestHi >> 17u)) &
                (DynamicTablePool::kActiveContentSets - 1u);
        };
        const uint64_t firstKeyMix = shareable ? (slotKeys[0].w0 ^ slotKeys[0].w1 ^ slotKeys[0].w2) : 0ull;
        const auto recordsCurrent = [&]() noexcept {
            if (!hasViewRecord) return true;
            const auto* store = cpuMirrorStorePtr_.load(std::memory_order_acquire);
            if (!store) return false;
            for (UINT i = 0u; i < clampedCount; ++i) {
                if ((slotKeys[i].w2 >> 56u) != 3u) continue;
                const auto& token = tokens[i];
                if (!store->IsRecordLiveWithKind(token.view.recordId,
                        UnpackGen(token.kindAndGen), UnpackKind(token.kindAndGen))) return false;
            }
            return true;
        };
        if (shareable) {
            cpuMirrorStats_.srvTableReuseCandidates.fetch_add(1ull, std::memory_order_relaxed);
            srcSetIdx = static_cast<size_t>(SplitMix64(uint64_t{index})) & (DynamicTablePool::kActiveSrcSets - 1u);
            const size_t keyBytes = static_cast<size_t>(clampedCount) * sizeof(DynamicTablePool::ActiveSlotKey);
            ComPtr<DynamicTableLease> existing;
            struct SlowShareCandidate {
                ComPtr<DynamicTableLease> lease;
                ShareEpochState state = ShareEpochState::Stale;
            };
            std::array<SlowShareCandidate, 2u * DynamicTablePool::kActiveWays> slowCandidates{};
            size_t slowCandidateCount = 0u;
            bool sawEpochReject = false, sawPrefixShort = false, sawKeyDiffCbvOnly = false;
            const auto keepCandidate = [&](DynamicTableLease* candidate, ShareEpochState state) noexcept {
                if (state == ShareEpochState::Current) {
                    if (candidate->TryAddRef()) existing.Attach(candidate);
                    return;
                }
                for (size_t i = 0u; i < slowCandidateCount; ++i) {
                    if (slowCandidates[i].lease.Get() == candidate) return;
                }
                if (candidate->TryAddRef()) {
                    auto& slow = slowCandidates[slowCandidateCount++];
                    slow.lease.Attach(candidate);
                    slow.state = state;
                }
            };
            if (auto* const shareTables = pool.ActiveSharePtr()) {
                {
                    std::shared_lock shareLock(
                        shareTables->srcLocks[srcSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                    for (const auto& way : shareTables->srcSets[srcSetIdx]) {
                        if (!way.lease || way.keyLo != uint64_t{index}) continue;
                        const auto epState = checkWayEpochs(way);
                        if (way.count > clampedCount &&
                            epState != ShareEpochState::CheckPendingPublications) {
                            // Wider cached leases serve shorter requests only for
                            // validated pending-publication candidates (P0-1C);
                            // otherwise rebuild at the exact requested size.
                            sawWiderSourceLease = true;
                            continue;
                        }
                        if (way.count < clampedCount) { sawPrefixShort = true; continue; }
                        if (way.maxUavShadowRelSlot > clampedCount) continue;
                        if (epState == ShareEpochState::Stale) { sawEpochReject = true; continue; }
                        auto* const cand = way.lease;
                        if (way.keyHi == firstKeyMix && cand->activeSlotKeys_.size() >= clampedCount &&
                            std::memcmp(cand->activeSlotKeys_.data(), slotKeys.data(), keyBytes) == 0) {
                            keepCandidate(cand, epState);
                            if (existing) break;
                        } else if (udProfEnabled && !sawKeyDiffCbvOnly &&
                                   cand->activeSlotKeys_.size() >= clampedCount) {
                            bool onlyCbvVaDiff = true, anyCbvDiff = false;
                            for (UINT k = 0u; k < clampedCount; ++k) {
                                const auto& a = cand->activeSlotKeys_[k];
                                const auto& b = slotKeys[k];
                                if (a == b) continue;
                                if ((a.w2 >> 56u) == 2u && a.w2 == b.w2 && a.w0 == b.w0) anyCbvDiff = true;
                                else { onlyCbvVaDiff = false; break; }
                            }
                            if (onlyCbvVaDiff && anyCbvDiff) sawKeyDiffCbvOnly = true;
                        }
                    }
                }
                if (!existing) {
                    ensureContentDigest();
                    std::shared_lock shareLock(
                        shareTables->contentLocks[contentSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                    for (auto& way : shareTables->contentSets[contentSetIdx]) {
                        if (!way.lease || way.keyLo != digestLo || way.keyHi != digestHi ||
                            way.count != clampedCount) continue;
                        const auto epState = checkWayEpochs(way);
                        if (epState == ShareEpochState::Stale) { sawEpochReject = true; continue; }
                        auto* const cand = way.lease;
                        if (cand->activeSlotKeys_.size() == clampedCount &&
                            std::memcmp(cand->activeSlotKeys_.data(), slotKeys.data(), keyBytes) == 0) {
                            keepCandidate(cand, epState);
                            if (existing) break;
                        }
                    }
                }
            }
            const auto guardGenerationsCurrent = [&](const DynamicTableLease& candidate) noexcept {
                if (candidate.HasDeferredPlaceholder() || candidate.HasRetiredUmaBacking()) return false;
                const bool candDeferred = hasDeferredUmaTex || candidate.HasDeferredUmaTex();
                const bool candLazy = hasLazySlot || candidate.HasLazySlot();
                const bool topOk = !candidate.HasUnresolvedSlot() ||
                    (vaTopologyEpoch_.load(std::memory_order_acquire) == topEpoch &&
                     (!candLazy || DirectMirrorCacheEpoch() == epoch));
                const bool defOk = !candDeferred ||
                    (deferredTexEvictEpoch_.load(std::memory_order_acquire) == texEvictEpoch &&
                     vaInvalidationEpoch_.load(std::memory_order_acquire) == invEpoch);
                return topOk && defOk && epochsCurrent();
            };
            const auto guardCurrent = [&](const DynamicTableLease& candidate) noexcept {
                return guardGenerationsCurrent(candidate) &&
                    (!hasPendingRaw || candidate.activePendingRawPublications_.empty() ||
                     AreLeasePendingVaShardsCurrent(
                         candidate, static_cast<UINT>(candidate.activePendingRawPublications_.size())));
            };
            const auto pendingPublicationsCurrent = [&](const DynamicTableLease& candidate) noexcept {
                const auto& publications = candidate.activePendingRawPublications_;
                if (hasLazySlot || hasDeferredUmaTex || candidate.HasUnresolvedSlot() ||
                    publications.size() < pendingRawCount) {
                    return false;
                }
                const auto* const registry = resourceRegistry_.get();
                UINT matchedPending = 0u;
                for (const auto& published : publications) {
                    if (published.slot >= clampedCount) continue;
                    ++matchedPending;
                    if (!IsPendingRawGuardCurrent(published.vaShard, published.vaEpoch)) return false;

                    // Read the current ready history only. Validation cannot decode, create a
                    // shadow or overwrite a slot owned by a recorded command list.
                    CpuMirrorToken ready{};
                    PendingRawEpochStamp stamp{};
                    std::shared_ptr<const MirrorViewRecord> record;
                    if (!ResolvePendingRawToken(tokens[published.slot], false, ready, nullptr, &record, &stamp) || !record ||
                        ready.view.recordId != published.recordId || ready.kindAndGen != published.kindAndGen ||
                        stamp.epochMode != kPendingRawEpochModeShardOk || stamp.guardShard != published.vaShard ||
                        stamp.epoch != published.vaEpoch || record->resource.Get() != published.resource ||
                        record->encodedStride != published.encodedStride ||
                        record->umaFallbackBufTitleVa.load(std::memory_order_acquire) != 0ull) {
                        return false;
                    }
                    if (record->projection.token) {
                        // A native pointer can be shared by multiple title windows or
                        // remapped with the same token. Check the published view's byte range.
                        const auto range = GetBufferProjectionRange(*record);
                        ScarlettResourceAddressRegistry::SpanMetadata backing{};
                        if (!registry || range.spanBytes == 0ull ||
                            !registry->TryPeekBufferMetadataAtAddress(published.resource, range.titleVa, backing, range.token) ||
                            !backing.isProjectedBuffer || backing.offset > backing.backingBytes ||
                            range.spanBytes > backing.backingBytes - backing.offset ||
                            backing.nativeBaseOffset > UINT64_MAX - backing.offset) {
                            return false;
                        }
                        UINT64 nativeOffset = 0ull, nativeSpan = 0ull;
                        bool needsShadow = false;
                        const bool hasNativeRange = record->kind == kCpuMirrorKindSrv
                            ? TryComputeRawTwinBufferSrvRange(record->srv, nativeOffset, nativeSpan, needsShadow)
                            : TryComputeRawTwinBufferUavRange(record->uav, nativeOffset, nativeSpan, needsShadow);
                        if (!hasNativeRange || nativeOffset != backing.nativeBaseOffset + backing.offset ||
                            nativeSpan != range.spanBytes) return false;
                    }
                    if (candidate.viewAddresses_) {
                        uint64_t titleVa = record->projection.token ? record->projection.titleVa :
                            record->cachedTitleVa.load(std::memory_order_acquire);
                        if (!record->projection.token && titleVa == 0ull) {
                            // cachedTitleVa 0 means uncached, not verified zero:
                            // registryless publication computes the address without
                            // storing it. Recompute that same value; record
                            // liveness above and the VA shard guard already
                            // reject own-record eviction and VA mutation.
                            const bool unordered = record->kind == kCpuMirrorKindUav;
                            titleVa = ComputeResourceViewTitleVa(record->resource.Get(), unordered,
                                unordered || record->useDefaultDesc ? nullptr : &record->srv,
                                unordered && !record->useDefaultDesc ? &record->uav : nullptr, registry);
                        }
                        if ((titleVa == UINT64_MAX ? 0ull : titleVa) != published.titleVa) return false;
                    }
                    if (record->kind == kCpuMirrorKindUav) {
                        const auto bindings = candidate.PublishedUavBindings();
                        const auto binding = std::lower_bound(bindings.begin(), bindings.end(), published.slot,
                            [](const auto& entry, UINT slot) noexcept { return entry.slot < slot; });
                        if (binding == bindings.end() || binding->slot != published.slot ||
                            binding->resource != published.resource || binding->counter ||
                            std::memcmp(&binding->desc, &record->uav, sizeof(record->uav)) != 0) return false;
                    }
                }
                return matchedPending == pendingRawCount;
            };
            bool triedPendingPublications = false;
            bool recordsCurrentCached = false;
            bool recordsCurrentValue = false;
            uint64_t recordsCurrentEpoch = 0ull;
            const auto recordsCurrentOnce = [&]() noexcept {
                const uint64_t curEpoch =
                    cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire);
                if (recordsCurrentCached && curEpoch == recordsCurrentEpoch) return recordsCurrentValue;
                const bool value = recordsCurrent();
                recordsCurrentCached = true;
                recordsCurrentValue = value;
                recordsCurrentEpoch = curEpoch;
                return value;
            };
            if (existing && !guardCurrent(*existing.Get())) existing.Reset();
            for (size_t i = 0u; !existing && i < slowCandidateCount; ++i) {
                auto& slow = slowCandidates[i];
                const bool pending = slow.state == ShareEpochState::CheckPendingPublications;
                if (pending && !triedPendingPublications) {
                    cpuMirrorStats_.pendingSrvTableCandidates.fetch_add(1ull, std::memory_order_relaxed);
                    triedPendingPublications = true;
                }
                const auto* const registry = pending ? resourceRegistry_.get() : nullptr;
                const uint64_t registryEpoch = registry ? registry->MutationEpoch() : 0ull;
                if (guardCurrent(*slow.lease.Get()) && recordsCurrentOnce() &&
                    (!pending || ((registryEpoch & 1ull) == 0ull && pendingPublicationsCurrent(*slow.lease.Get()))) &&
                    guardGenerationsCurrent(*slow.lease.Get()) && (!registry || registry->MutationEpoch() == registryEpoch)) {
                    if (pending) {
                        cpuMirrorStats_.pendingSrvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                    } else {
                        pool.shareDiag_.liveRecHits.fetch_add(1ull, std::memory_order_relaxed);
                    }
                    if (slow.lease->Count() == clampedCount) {
                        slow.lease->verifiedRecordEvictEpoch_.store(recEvictEpoch, std::memory_order_release);
                        slow.lease->verifiedDirectMirrorEpoch_.store(epoch, std::memory_order_release);
                        if (pending) {
                            slow.lease->verifiedPendingEvictEpoch_.store(pendingEvictEpoch, std::memory_order_release);
                        }
                    }
                    existing = std::move(slow.lease);
                } else {
                    sawEpochReject = true;
                }
            }
            if (existing) {
                existing->verifiedDirectMirrorEpoch_.store(epoch, std::memory_order_release);
                // P01-A/C: Backfill or upgrade srcSets when an active-share hit is RO-guarded
                // OR eligible for unarmed hot-ring SIMD token-compare fast reuse.
                const bool backfillRoOk =
                    preReadMutStamp != nullptr && preReadRoProof != nullptr &&
                    preReadRoProof->valid != 0u &&
                    matchedHeap->SnapshotTableMutationStamp(index, clampedCount) == *preReadMutStamp &&
                    matchedHeap->VerifyRangeRoProof(*preReadRoProof);
                const bool backfillTokenCmpOk =
                    !backfillRoOk &&
                    clampedCount <= kSmallMirroredTableMax &&
                    matchedHeap->mirrorXboxCpu_ &&
                    matchedHeap->mirrorRangeValidated_ &&
                    matchedHeap->cpuRanges_[0].increment == sizeof(CpuMirrorToken) &&
                    existing->activeTokenSnapshot_.size() >= clampedCount &&
                    (!hasNonTokenSlot || preReadMutStamp != nullptr);
                if (effectiveHalfViewRelSlots.empty() &&
                    (!hasTitleBackedCbv || existing->fastCbvEligible_) &&
                    (backfillRoOk || backfillTokenCmpOk)) {
                    if (auto* const shareTables = pool.ActiveSharePtr()) {
                        constexpr size_t kWays = DynamicTablePool::kActiveWays;
                        std::unique_lock shareLock(
                            shareTables->srcLocks[srcSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                        const int32_t curSrcSlot = existing->activeSrcSlot_.load(std::memory_order_acquire);
                        if (curSrcSlot >= 0) {
                            const size_t curS = static_cast<size_t>(curSrcSlot) / kWays;
                            const size_t curW = static_cast<size_t>(curSrcSlot) % kWays;
                            if (curS == srcSetIdx) {
                                auto& w = shareTables->srcSets[srcSetIdx][curW];
                                if (w.lease == existing.Get() && w.keyLo == uint64_t{index} &&
                                    w.count == clampedCount &&
                                    (!w.fastReuseEligible || (w.fastReuseUsesTokenCmp && backfillRoOk))) {
                                    w.tableMutGen = (backfillRoOk || hasNonTokenSlot) ? *preReadMutStamp : TableMutationStamp{};
                                    w.roProof = backfillRoOk ? *preReadRoProof : RangeRoProof{};
                                    w.fastReuseEligible = true;
                                    w.fastReuseUsesTokenCmp = !backfillRoOk;
                                    cpuMirrorStats_.fastReuseBackfillUpgrades.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        } else if (existing->Count() == clampedCount && epochsCurrent()) {
                            auto& srcWays = shareTables->srcSets[srcSetIdx];
                            size_t dstWay = kWays, emptyWay = kWays, staleWay = kWays;
                            for (size_t w = 0u; w < kWays; ++w) {
                                if (!srcWays[w].lease) { emptyWay = w; break; }
                                if (staleWay == kWays && wayNeedsReplacement(srcWays[w])) staleWay = w;
                            }
                            dstWay = (emptyWay < kWays) ? emptyWay : (staleWay < kWays) ? staleWay
                                : static_cast<size_t>(shareTables->srcNextWay[srcSetIdx]++ & (kWays - 1u));
                            const int32_t newSlotId = static_cast<int32_t>(srcSetIdx * kWays + dstWay);
                            int32_t expectedNeg = -1;
                            if (existing->activeSrcSlot_.compare_exchange_strong(
                                    expectedNeg, newSlotId, std::memory_order_acq_rel, std::memory_order_acquire)) {
                                if (srcWays[dstWay].lease &&
                                    srcWays[dstWay].lease->activeSrcSlot_.load(std::memory_order_relaxed) == newSlotId) {
                                    srcWays[dstWay].lease->activeSrcSlot_.store(-1, std::memory_order_release);
                                }
                                srcWays[dstWay] = DynamicTablePool::ActiveTableWay{
                                    existing.Get(), uint64_t{index}, firstKeyMix, epoch, invEpoch, recEvictEpoch,
                                    pendingEvictEpoch, texEvictEpoch, topEpoch,
                                    (backfillRoOk || hasNonTokenSlot) ? *preReadMutStamp : TableMutationStamp{},
                                    backfillRoOk ? *preReadRoProof : RangeRoProof{},
                                    clampedCount, existing->maxUavShadowRelSlot_, pendingRawCount, tailMask,
                                    hasNonTokenSlot, hasViewRecord, hasPendingRaw,
                                    hasLazySlot || existing->HasLazySlot(),
                                    hasDeferredUmaTex || existing->HasDeferredUmaTex(),
                                    existing->HasUnresolvedSlot(), false, hasTitleBackedCbv, true, !backfillRoOk};
                                cpuMirrorStats_.fastReuseBackfillUpgrades.fetch_add(1ull, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                pool.activeShareHits.fetch_add(1ull, std::memory_order_relaxed);
                cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                if (existing->ResourceAccessSummary()) {
                    cpuMirrorStats_.accessSummaryReused.fetch_add(1ull, std::memory_order_relaxed);
                }
                return publishLease(existing, clampedCount);
            }
            if (sawEpochReject) pool.shareDiag_.epochReject.fetch_add(1ull, std::memory_order_relaxed);
            else if (sawPrefixShort) pool.shareDiag_.prefixShort.fetch_add(1ull, std::memory_order_relaxed);
            else if (sawKeyDiffCbvOnly) pool.shareDiag_.keyDiffCbvOnly.fetch_add(1ull, std::memory_order_relaxed);
        }

        // P01-B: Persistent CPU-only DescriptorBindingPlan cache.
        // Separates stable SRV/UAV descriptors + immutable TableResourceAccessSummary
        // from transient per-draw CBVs, surviving frame retirements and hot-ring rotation.
        const bool planEligible =
            shareable &&
            clampedCount <= DescriptorBindingPlanCache::kMaxPlanSlots &&
            effectiveHalfViewRelSlots.empty() &&
            !hasNonTokenSlot && !hasLazySlot;
        std::array<DynamicTablePool::ActiveSlotKey, DescriptorBindingPlanCache::kMaxPlanSlots> stableSlotKeys{};
        uint64_t stableKeyLo = 0ull, stableKeyHi = 0ull, stablePreTag = 0ull;
        uint32_t stableSetIdx = 0u, stableStripeIdx = 0u, stableBasePlan = 0u;
        DescriptorBindingPlanCache* planCache = nullptr;
        if (planEligible) {
            planCache = EnsureBindingPlanCache();
            if (planCache) {
                const uint64_t tailBits = uint64_t{tailMask} << 40u;
                stableKeyLo = SplitMix64(uint64_t{clampedCount} ^ cbvSlotMask ^ 0x517CC1B727220A95ull);
                stableKeyHi = SplitMix64((uint64_t{clampedCount} << 16u) ^ tailBits ^ 0x9E3779B97F4A7C15ull);
                for (UINT i = 0u; i < clampedCount; ++i) {
                    if ((cbvSlotMask & (uint64_t{1} << i)) != 0ull) {
                        stableSlotKeys[i] = DynamicTablePool::ActiveSlotKey{0ull, 0ull, (2ull << 56u) | tailBits};
                    } else {
                        stableSlotKeys[i] = slotKeys[i];
                    }
                    const auto& sk = stableSlotKeys[i];
                    stableKeyLo = SplitMix64(stableKeyLo ^ sk.w0);
                    stableKeyHi = SplitMix64(stableKeyHi ^ (sk.w1 ^ (uint64_t{i} << 48u)));
                    stableKeyLo = SplitMix64(stableKeyLo ^ sk.w2);
                    stableKeyHi = SplitMix64(stableKeyHi ^ std::rotl(sk.w0 ^ sk.w2, 23));
                }
                stablePreTag = SplitMix64(stableKeyLo ^ SplitMix64(stableKeyHi));
                if (stablePreTag == 0ull) stablePreTag = 1ull;
                stableSetIdx = static_cast<uint32_t>(stablePreTag) & (DescriptorBindingPlanCache::kSetCount - 1u);
                stableStripeIdx = DescriptorBindingPlanCache::StripeForSet(stableSetIdx);
                stableBasePlan = stableSetIdx * DescriptorBindingPlanCache::kWays;
            }
        }

        auto lease = leaseExactTable(clampedCount);
        if (!lease) return recordResolveFailure(failureReason, E_OUTOFMEMORY, clampedCount);
        // A wider candidate only caused a rebuild if neither share path found an exact lease.
        if (sawWiderSourceLease) {
            cpuMirrorStats_.drawTableMismatchRebuilds.fetch_add(1ull, std::memory_order_relaxed);
        }

        const UINT leaseBase = lease->BaseIndex();
        const bool allNeedRawTwin = matchedHeap->HasRawTwinStaging() &&
            matchedHeap->HasRawTwinSlot(leaseBase) &&
            matchedHeap->HasRawTwinSlot(leaseBase + clampedCount - 1u);
        const bool anyNeedRawTwin = matchedHeap->HasRawTwinStaging() &&
            (matchedHeap->HasRawTwinSlot(leaseBase) ||
             matchedHeap->HasRawTwinSlot(leaseBase + clampedCount - 1u));
        const bool uniformRawTwin = (allNeedRawTwin == anyNeedRawTwin);
        uint64_t* const snapPlanMappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
        const bool requireViewAddrPlan = (snapPlanMappedVa != nullptr);

        HRESULT hr = E_FAIL;
        bool materializedFromPlan = false;
        if (planEligible && planCache != nullptr && uniformRawTwin) {
            uint32_t tagMask = 0u;
            for (uint32_t w = 0u; w < DescriptorBindingPlanCache::kWays; ++w) {
                if (planCache->preTags[stableBasePlan + w].load(std::memory_order_acquire) == stablePreTag) {
                    tagMask |= (1u << w);
                }
            }
            if (tagMask != 0u) {
                bool planHit = false;
                bool planCopyOom = false;
                bool planHasStride = false;
                bool planHasTitleVa = false;
                bool planHasDeferredTex = false;
                std::array<uint32_t, DescriptorBindingPlanCache::kMaxPlanSlots> hitStrides{};
                std::array<uint64_t, DescriptorBindingPlanCache::kMaxPlanSlots> hitViewAddrs{};
                std::vector<DescriptorBindingPlanCache::TexUavMark> hitTexUavMarks;
                bool needRecVerifyRetry = false;
                const auto tryPlanLookupPass = [&](bool allowStaleRecEpoch) noexcept {
                    std::shared_lock<descriptor_bridge_detail::SrwLock> planReadLock(
                        planCache->stripes[stableStripeIdx].lock);
                    const size_t stableKeyBytes =
                        static_cast<size_t>(clampedCount) * sizeof(DynamicTablePool::ActiveSlotKey);
                    for (uint32_t w = 0u; w < DescriptorBindingPlanCache::kWays; ++w) {
                        if ((tagMask & (1u << w)) == 0u) continue;
                        const uint32_t pIdx = stableBasePlan + w;
                        const auto& pe = planCache->entries[pIdx];
                        if ((pe.flags & DescriptorBindingPlanCache::kFlagValid) == 0u ||
                            pe.stableKeyLo != stableKeyLo || pe.stableKeyHi != stableKeyHi ||
                            pe.slotCount != clampedCount || pe.cbvSlotMask != cbvSlotMask ||
                            pe.rawUavDwordMask != tailMask) {
                            continue;
                        }
                        if (allNeedRawTwin && (pe.flags & DescriptorBindingPlanCache::kFlagHasRawTwin) == 0u) {
                            continue;
                        }
                        if (requireViewAddrPlan && (pe.flags & DescriptorBindingPlanCache::kFlagHasTitleVa) == 0u) {
                            continue;
                        }
                        if (pe.recEvictEpoch != recEvictEpoch && hasViewRecord && !allowStaleRecEpoch) {
                            needRecVerifyRetry = true;
                            continue;
                        }
                        if ((pe.flags & DescriptorBindingPlanCache::kFlagHasDeferredUmaTex) != 0u &&
                            (pe.texEvictEpoch != texEvictEpoch || pe.invEpoch != invEpoch)) {
                            continue;
                        }
                        if (hasPendingRaw || (pe.flags & DescriptorBindingPlanCache::kFlagHasPendingRaw) != 0u) {
                            if (pe.pendingRawPublications.size() != pendingRawCount) continue;
                            bool shardsOk = true;
                            for (const auto& pub : pe.pendingRawPublications) {
                                if (!IsPendingRawGuardCurrent(pub.vaShard, pub.vaEpoch)) {
                                    shardsOk = false;
                                    break;
                                }
                            }
                            if (!shardsOk) continue;
                        }
                        if (pe.stableSlotKeys.size() != clampedCount ||
                            std::memcmp(pe.stableSlotKeys.data(), stableSlotKeys.data(), stableKeyBytes) != 0) {
                            continue;
                        }
                        try {
                            const D3D12_CPU_DESCRIPTOR_HANDLE dstVisBase{
                                static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(leaseBase))};
                            device_->CopyDescriptorsSimple(
                                clampedCount, dstVisBase, planCache->PlanCpuAt(pIdx, 0u),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            if (allNeedRawTwin) {
                                device_->CopyDescriptorsSimple(
                                    clampedCount, matchedHeap->RawTwinVisibleCpuAt(leaseBase),
                                    planCache->PlanRawCpuAt(pIdx, 0u),
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            }
                            for (const auto& r : pe.retainedResources) {
                                lease->PushResource(r);
                            }
                            if (!pe.retainedViews.empty()) {
                                lease->views_.insert(
                                    lease->views_.end(), pe.retainedViews.begin(), pe.retainedViews.end());
                            }
                            lease->publishedUavBindings_ = pe.publishedUavBindings;
                            lease->activePendingRawPublications_ = pe.pendingRawPublications;
                            lease->resourceAccessSummary_ = pe.accessSummary;
                            planHasDeferredTex =
                                (pe.flags & DescriptorBindingPlanCache::kFlagHasDeferredUmaTex) != 0u;
                            planHasStride =
                                (pe.flags & DescriptorBindingPlanCache::kFlagHasNonZeroStride) != 0u &&
                                pe.strides.size() >= clampedCount;
                            if (planHasStride) {
                                std::copy_n(pe.strides.data(), clampedCount, hitStrides.data());
                            }
                            planHasTitleVa =
                                (pe.flags & DescriptorBindingPlanCache::kFlagHasTitleVa) != 0u &&
                                pe.viewAddrs.size() >= clampedCount;
                            if (planHasTitleVa) {
                                std::copy_n(pe.viewAddrs.data(), clampedCount, hitViewAddrs.data());
                            }
                            hitTexUavMarks = pe.texUavMarks;
                            planHit = true;
                        } catch (const std::bad_alloc&) {
                            planHit = false;
                            planCopyOom = true;
                        }
                        break;
                    }
                };
                tryPlanLookupPass(/*allowStaleRecEpoch=*/false);
                if (!planHit && !planCopyOom && needRecVerifyRetry && recordsCurrent()) {
                    tryPlanLookupPass(/*allowStaleRecEpoch=*/true);
                }
                if (planCopyOom) {
                    return recordResolveFailure("plan_copy_bad_alloc", E_OUTOFMEMORY);
                }
                if (planHit) {
                    bool patchOk = true;
                    for (const auto& tm : hitTexUavMarks) {
                        if (tm.resource) {
                            GpuWrittenResourceTracker::Instance().MarkWritten(tm.resource, tm.begin, tm.end);
                        }
                    }
                    uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                    ID3D12Resource* strideRes = nullptr;
                    if (planHasStride) {
                        if (!mapped) {
                            strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                            mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                        }
                        if (!mapped) {
                            return recordResolveFailure("plan_stride_buffer_oom", E_OUTOFMEMORY);
                        }
                        lease->hasNonZeroStride_ = true;
                        for (UINT i = 0u; i < clampedCount; ++i) {
                            const UINT dstSlot = leaseBase + i;
                            if (dstSlot < Heap::kLiveStrideTableDwords) mapped[dstSlot] = hitStrides[i];
                        }
                    }
                    if (snapPlanMappedVa && planHasTitleVa) {
                        for (UINT i = 0u; i < clampedCount; ++i) {
                            const UINT dstSlot = leaseBase + i;
                            if (dstSlot < Heap::kLiveViewAddressEntries) snapPlanMappedVa[dstSlot] = hitViewAddrs[i];
                        }
                    }
                    uint64_t patchedCbvs = 0ull;
                    uint64_t cbvBits = cbvSlotMask;
                    while (cbvBits != 0ull) {
                        const UINT relIdx = static_cast<UINT>(std::countr_zero(cbvBits));
                        cbvBits &= cbvBits - 1ull;
                        const auto& tok = tokens[relIdx];
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(leaseBase + relIdx))};
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstRawVis = allNeedRawTwin
                            ? matchedHeap->RawTwinVisibleCpuAt(leaseBase + relIdx)
                            : D3D12_CPU_DESCRIPTOR_HANDLE{};
                        if (tok.cbv.titleSize != 0u) {
                            const PreRestagedCbvSlot* pre = PreRestagedCbvView(localPreCbvs).Find(relIdx);
                            if (!pre || !pre->valid) {
                                patchOk = false;
                                break;
                            }
                            try {
                                lease->cbvSnapshots_.push_back(pre->snapshot);
                            } catch (const std::bad_alloc&) {
                                return recordResolveFailure("plan_cbv_bad_alloc", E_OUTOFMEMORY);
                            }
                            device_->CreateConstantBufferView(&pre->desc, dstVis);
                            if (allNeedRawTwin) {
                                WriteRawTwinCbvToHandles(*matchedHeap, &pre->desc, {}, dstRawVis);
                            }
                            ++patchedCbvs;
                        } else if (tok.cbv.gpuVa != 0ull && tok.cbv.alignedSize != 0u) {
                            // Native (non-title-backed) CBV tokens carry only gpuVa/alignedSize
                            // with titleAddr/titleSize == 0. The captured plan slot holds the
                            // null written by planWriteNull at capture time, so replay must
                            // rewrite the direct descriptor; the GPU reads contents in place.
                            const D3D12_CONSTANT_BUFFER_VIEW_DESC directCbv{tok.cbv.gpuVa, tok.cbv.alignedSize};
                            device_->CreateConstantBufferView(&directCbv, dstVis);
                            if (allNeedRawTwin) {
                                WriteRawTwinCbvToHandles(*matchedHeap, &directCbv, {}, dstRawVis);
                            }
                            ++patchedCbvs;
                        }
                    }
                    if (!patchOk) {
                        return recordResolveFailure("plan_cbv_snapshot_failed", E_FAIL);
                    }
                    if (patchedCbvs != 0ull) {
                        cpuMirrorStats_.cbvMirrored.fetch_add(patchedCbvs, std::memory_order_relaxed);
                    }
                    lease->hasDeferredUmaTex_ = planHasDeferredTex;
                    lease->hasPublishedUavBindings_ = true;
                    if (cpuMirrorRecordEvictionEpoch_.load(std::memory_order_acquire) == recEvictEpoch) {
                        lease->verifiedRecordEvictEpoch_.store(recEvictEpoch, std::memory_order_release);
                    }
                    if (pendingRawCacheEvictionEpoch_.load(std::memory_order_acquire) == pendingEvictEpoch) {
                        lease->verifiedPendingEvictEpoch_.store(pendingEvictEpoch, std::memory_order_release);
                    }
                    if (DirectMirrorCacheEpoch() == epoch) {
                        lease->verifiedDirectMirrorEpoch_.store(epoch, std::memory_order_release);
                    }
                    attachLeaseAuxBuffers(*lease.Get(), mapped, strideRes, snapPlanMappedVa);
                    hr = publishLease(lease);
                    materializedFromPlan = SUCCEEDED(hr);
                    if (materializedFromPlan) {
                        if (cbvSlotMask != 0ull) {
                            cpuMirrorStats_.bindingPlanCbvPatchHits.fetch_add(1ull, std::memory_order_relaxed);
                        } else {
                            cpuMirrorStats_.bindingPlanHits.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        if ((*outLease)->ResourceAccessSummary()) {
                            cpuMirrorStats_.accessSummaryReused.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    }
                }
            }
            if (!materializedFromPlan) {
                cpuMirrorStats_.bindingPlanMisses.fetch_add(1ull, std::memory_order_relaxed);
            }
        }

        BindingPlanCaptureCtx planCapture{};
        struct PlanScratchGuard {
            DescriptorBindingPlanCache* cache = nullptr;
            uint32_t bit = UINT32_MAX;
            ~PlanScratchGuard() noexcept {
                if (cache && bit != UINT32_MAX) cache->ReleaseScratchTable(bit);
            }
        } planScratchGuard{};
        if (!materializedFromPlan) {
            if (planEligible && planCache != nullptr && uniformRawTwin &&
                (!allNeedRawTwin || planCache->EnsureRawTwinHeaps(device_.Get()))) {
                const uint32_t st = planCache->AcquireScratchTable();
                if (st != UINT32_MAX) {
                    planScratchGuard.cache = planCache;
                    planScratchGuard.bit = st;
                    planCapture.cache = planCache;
                    planCapture.scratchTable = st;
                    planCapture.captureRawTwin = allNeedRawTwin;
                    planCapture.snapSweepSeq = planCache->sweepSeq.load(std::memory_order_seq_cst);
                    planCapture.snapPurgeSeq = planCache->purgeSeq.load(std::memory_order_seq_cst);
                    planCapture.captureValid =
                        (planCache->activeSweeps.load(std::memory_order_seq_cst) == 0u);
                }
            }
            hr = populateMirroredLease(
                lease, clampedCount, tokens, clampedCount, PreRestagedCbvView(localPreCbvs),
                shareable && !hasLazySlot && !hasDeferredUmaTex ? pendingRawCount : 0u,
                planCapture.captureValid ? &planCapture : nullptr);
        }
        if (SUCCEEDED(hr) && shareable && *outLease && epochsCurrent()) {
            auto& snapshot = *outLease->Get();
            const bool hasUnres = snapshot.HasUnresolvedSlot();
            const bool effectiveHasDeferredTex = hasDeferredUmaTex || snapshot.HasDeferredUmaTex();
            const bool effectiveHasLazySlot = hasLazySlot || snapshot.HasLazySlot();
            const auto publishEpochsCurrent = [&]() noexcept -> bool {
                return epochsCurrent() &&
                    (!effectiveHasDeferredTex ||
                     (deferredTexEvictEpoch_.load(std::memory_order_acquire) == texEvictEpoch &&
                      vaInvalidationEpoch_.load(std::memory_order_acquire) == invEpoch)) &&
                    (!effectiveHasLazySlot || !hasUnres || DirectMirrorCacheEpoch() == epoch);
            };
            if (!snapshot.HasDeferredPlaceholder() && publishEpochsCurrent() &&
                (!hasUnres || vaTopologyEpoch_.load(std::memory_order_acquire) == topEpoch)) {
                try {
                    // Publish captured stable SRV/UAV template into persistent DescriptorBindingPlanCache.
                    if (!materializedFromPlan && planCapture.captureValid && planCache != nullptr &&
                        !hasUnres && !effectiveHasLazySlot && snapshot.UavShadows().empty() &&
                        (!hasPendingRaw || snapshot.activePendingRawPublications_.size() == pendingRawCount)) {
                        std::vector<ComPtr<ID3D12Resource>> planRes;
                        std::vector<const ID3D12Resource*> planRawPtrs;
                        const size_t totalRes =
                            static_cast<size_t>(snapshot.inlineResourceCount_) + snapshot.resources_.size();
                        planRes.reserve(totalRes);
                        planRawPtrs.reserve(totalRes);
                        const auto addPlanRes = [&](const ComPtr<ID3D12Resource>& r) {
                            if (!r) return;
                            ID3D12Resource* const raw = r.Get();
                            for (const ID3D12Resource* existingPtr : planRawPtrs) {
                                if (existingPtr == raw) return;
                            }
                            planRes.push_back(r);
                            planRawPtrs.push_back(raw);
                        };
                        for (uint8_t rIdx = 0u; rIdx < snapshot.inlineResourceCount_; ++rIdx) {
                            addPlanRes(snapshot.inlineResources_[rIdx]);
                        }
                        for (const auto& r : snapshot.resources_) {
                            addPlanRes(r);
                        }
                        for (const auto& v : snapshot.views_) {
                            if (!v) continue;
                            addPlanRes(v->resource);
                            addPlanRes(v->counter);
                            addPlanRes(v->viewAddressSource);
                        }
                        DescriptorBindingPlanCache::PlanEntry displaced{};
                        {
                            auto& stripe = planCache->stripes[stableStripeIdx];
                            std::unique_lock<descriptor_bridge_detail::SrwLock> planWriteLock(stripe.lock);
                            if (planCache->activeSweeps.load(std::memory_order_acquire) == 0u &&
                                planCache->sweepSeq.load(std::memory_order_acquire) == planCapture.snapSweepSeq) {
                                static_cast<void>(DescriptorBindingPlanCache::MarkStripeBloomLocked(
                                    stripe, planRawPtrs.data(), planRawPtrs.size()));
                                if (planCache->activeSweeps.load(std::memory_order_seq_cst) == 0u &&
                                    planCache->sweepSeq.load(std::memory_order_seq_cst) == planCapture.snapSweepSeq &&
                                    !planCache->WasAnyResourcePurgedSince(
                                        planCapture.snapPurgeSeq, planRawPtrs.data(), planRawPtrs.size())) {
                                    uint32_t victimWay = DescriptorBindingPlanCache::kWays;
                                    uint32_t emptyWay = DescriptorBindingPlanCache::kWays;
                                    for (uint32_t w = 0u; w < DescriptorBindingPlanCache::kWays; ++w) {
                                        const auto& curP = planCache->entries[stableBasePlan + w];
                                        if ((curP.flags & DescriptorBindingPlanCache::kFlagValid) == 0u) {
                                            if (emptyWay == DescriptorBindingPlanCache::kWays) emptyWay = w;
                                        } else if (curP.stableKeyLo == stableKeyLo &&
                                                   curP.stableKeyHi == stableKeyHi &&
                                                   curP.slotCount == clampedCount &&
                                                   curP.cbvSlotMask == cbvSlotMask) {
                                            victimWay = w;
                                            break;
                                        }
                                    }
                                    if (victimWay == DescriptorBindingPlanCache::kWays) {
                                        if (emptyWay < DescriptorBindingPlanCache::kWays) {
                                            victimWay = emptyWay;
                                        } else {
                                            const uint8_t nextToggle = static_cast<uint8_t>(
                                                (planCache->setVictimToggle[stableSetIdx] + 1u) &
                                                (DescriptorBindingPlanCache::kWays - 1u));
                                            planCache->setVictimToggle[stableSetIdx] = nextToggle;
                                            victimWay = static_cast<uint32_t>(nextToggle);
                                        }
                                    }
                                    const uint32_t dstPlanIdx = stableBasePlan + victimWay;
                                    auto& dstP = planCache->entries[dstPlanIdx];
                                    const bool wasValid =
                                        (dstP.flags & DescriptorBindingPlanCache::kFlagValid) != 0u;
                                    const bool wasPendingRaw = wasValid &&
                                        (dstP.flags & DescriptorBindingPlanCache::kFlagHasPendingRaw) != 0u;
                                    device_->CopyDescriptorsSimple(
                                        clampedCount, planCache->PlanCpuAt(dstPlanIdx, 0u),
                                        planCache->ScratchCpuAt(planCapture.scratchTable, 0u),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                    if (planCapture.captureRawTwin) {
                                        device_->CopyDescriptorsSimple(
                                            clampedCount, planCache->PlanRawCpuAt(dstPlanIdx, 0u),
                                            planCache->ScratchRawCpuAt(planCapture.scratchTable, 0u),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                                    }
                                    displaced = std::move(dstP);
                                    dstP = DescriptorBindingPlanCache::PlanEntry{};
                                    dstP.stableKeyLo = stableKeyLo;
                                    dstP.stableKeyHi = stableKeyHi;
                                    dstP.cbvSlotMask = cbvSlotMask;
                                    dstP.invEpoch = invEpoch;
                                    dstP.recEvictEpoch = recEvictEpoch;
                                    dstP.texEvictEpoch = texEvictEpoch;
                                    dstP.slotCount = static_cast<uint16_t>(clampedCount);
                                    dstP.rawUavDwordMask = tailMask;
                                    uint8_t pFlags = DescriptorBindingPlanCache::kFlagValid;
                                    if (hasPendingRaw) pFlags |= DescriptorBindingPlanCache::kFlagHasPendingRaw;
                                    if (effectiveHasDeferredTex) {
                                        pFlags |= DescriptorBindingPlanCache::kFlagHasDeferredUmaTex;
                                    }
                                    if (planCapture.captureRawTwin) {
                                        pFlags |= DescriptorBindingPlanCache::kFlagHasRawTwin;
                                    }
                                    if (planCapture.hasTitleVa) {
                                        pFlags |= DescriptorBindingPlanCache::kFlagHasTitleVa;
                                        dstP.viewAddrs.assign(
                                            planCapture.viewAddrs.data(), planCapture.viewAddrs.data() + clampedCount);
                                    }
                                    if (planCapture.hasNonZeroStride) {
                                        pFlags |= DescriptorBindingPlanCache::kFlagHasNonZeroStride;
                                        dstP.strides.assign(
                                            planCapture.strides.data(), planCapture.strides.data() + clampedCount);
                                    }
                                    dstP.flags = pFlags;
                                    dstP.stableSlotKeys.assign(
                                        stableSlotKeys.data(), stableSlotKeys.data() + clampedCount);
                                    dstP.retainedResources = std::move(planRes);
                                    dstP.retainedViews = snapshot.views_;
                                    dstP.publishedUavBindings = snapshot.publishedUavBindings_;
                                    dstP.pendingRawPublications = snapshot.activePendingRawPublications_;
                                    dstP.texUavMarks = std::move(planCapture.texUavMarks);
                                    dstP.accessSummary = snapshot.resourceAccessSummary_;
                                    if (!wasValid) {
                                        stripe.activeCount.store(
                                            stripe.activeCount.load(std::memory_order_relaxed) + 1u,
                                            std::memory_order_release);
                                    }
                                    if (hasPendingRaw && !wasPendingRaw) {
                                        stripe.pendingRawCount.store(
                                            stripe.pendingRawCount.load(std::memory_order_relaxed) + 1u,
                                            std::memory_order_release);
                                    } else if (!hasPendingRaw && wasPendingRaw) {
                                        const uint32_t prevPr =
                                            stripe.pendingRawCount.load(std::memory_order_relaxed);
                                        if (prevPr > 0u) {
                                            stripe.pendingRawCount.store(prevPr - 1u, std::memory_order_release);
                                        }
                                    }
                                    planCache->preTags[dstPlanIdx].store(stablePreTag, std::memory_order_release);
                                    cpuMirrorStats_.bindingPlanPublishes.fetch_add(1ull, std::memory_order_relaxed);
                                }
                            }
                        }
                    }

                    snapshot.activeSlotKeys_.assign(slotKeys.data(), slotKeys.data() + clampedCount);
                    if (clampedCount <= kSmallMirroredTableMax && effectiveHalfViewRelSlots.empty() &&
                        matchedHeap->mirrorXboxCpu_ && matchedHeap->mirrorRangeValidated_ &&
                        matchedHeap->cpuRanges_[0].increment == sizeof(CpuMirrorToken)) {
                        snapshot.activeTokenSnapshot_.assign(tokens, tokens + clampedCount);
                    }
                    snapshot.verifiedRecordEvictEpoch_.store(recEvictEpoch, std::memory_order_release);
                    snapshot.verifiedPendingEvictEpoch_.store(pendingEvictEpoch, std::memory_order_release);
                    snapshot.verifiedDirectMirrorEpoch_.store(epoch, std::memory_order_release);
                    snapshot.fastCbvCount_ = fastCbvCount;
                    if (fastCbvCount != 0u) {
                        std::copy_n(fastCbvChecks.data(), fastCbvCount, snapshot.fastCbvChecks_.data());
                    }
                    snapshot.fastCbvEligible_ = (!hasTitleBackedCbv || !fastCbvOverflow);
                    if (auto* const shareTables = pool.EnsureActiveShareTables()) {
                        ensureContentDigest();
                        const bool curHasHalfView = !effectiveHalfViewRelSlots.empty();
                        const bool roProofOk =
                            preReadMutStamp != nullptr && preReadRoProof != nullptr &&
                            preReadRoProof->valid != 0u &&
                            matchedHeap->SnapshotTableMutationStamp(index, clampedCount) == *preReadMutStamp &&
                            matchedHeap->VerifyRangeRoProof(*preReadRoProof);
                        const bool cbvFastOk = (!hasTitleBackedCbv || snapshot.fastCbvEligible_);
                        const bool canTokenCmpReuse =
                            !roProofOk && cbvFastOk && !curHasHalfView &&
                            snapshot.activeTokenSnapshot_.size() >= clampedCount &&
                            (!hasNonTokenSlot || preReadMutStamp != nullptr);
                        const bool srcFastReuseOk = cbvFastOk && !curHasHalfView && (roProofOk || canTokenCmpReuse);
                        const bool srcUsesTokenCmp = !roProofOk && canTokenCmpReuse;
                        if (!srcFastReuseOk && !curHasHalfView) {
                            if (!cbvFastOk) {
                                cpuMirrorStats_.fastReusePublishHasTitleCbv.fetch_add(1ull, std::memory_order_relaxed);
                            } else if (preReadRoProof != nullptr && preReadRoProof->valid == 0u) {
                                cpuMirrorStats_.fastReusePublishRoUnarmed.fetch_add(1ull, std::memory_order_relaxed);
                            }
                        }
                        const TableMutationStamp wayMutStamp =
                            (roProofOk || (srcUsesTokenCmp && hasNonTokenSlot && preReadMutStamp != nullptr))
                                ? *preReadMutStamp : TableMutationStamp{};
                        const RangeRoProof wayRoProof = roProofOk ? *preReadRoProof : RangeRoProof{};
                        const auto makeWay = [&](uint64_t kLo, uint64_t kHi, bool forSrcWay) noexcept {
                            return DynamicTablePool::ActiveTableWay{
                                &snapshot, kLo, kHi, epoch, invEpoch, recEvictEpoch, pendingEvictEpoch,
                                texEvictEpoch, topEpoch,
                                forSrcWay ? wayMutStamp : TableMutationStamp{},
                                forSrcWay ? wayRoProof : RangeRoProof{},
                                clampedCount, snapshot.maxUavShadowRelSlot_, pendingRawCount, tailMask,
                                hasNonTokenSlot, hasViewRecord, hasPendingRaw, effectiveHasLazySlot,
                                effectiveHasDeferredTex,
                                hasUnres, curHasHalfView, hasTitleBackedCbv,
                                forSrcWay && srcFastReuseOk, forSrcWay && srcUsesTokenCmp};
                        };
                        constexpr size_t kWays = DynamicTablePool::kActiveWays;
                        ComPtr<DynamicTableLease> published;
                        const bool canCoalesce = !hasUnres && !hasNonTokenSlot &&
                            !effectiveHasLazySlot && !effectiveHasDeferredTex &&
                            snapshot.UavShadows().empty() && snapshot.PublishedUavBindings().empty() &&
                            snapshot.activePendingRawPublications_.size() == pendingRawCount;
                        // Keep only immutable descriptor snapshots. Binding
                        // still revalidates the source and all existing epochs.
                        snapshot.frameRetentionEligible_ = canCoalesce && !hasCbv && !hasPendingRaw &&
                            !curHasHalfView && !snapshot.HasDeferredPlaceholder() &&
                            snapshot.Count() <= pool.capacity / RetainedFrameTables::kPoolBudgetDivisor;
                        const auto samePublication = [](const auto& a, const auto& b) noexcept {
                            return a.slot == b.slot && a.resource == b.resource && a.vaShard == b.vaShard &&
                                a.vaEpoch == b.vaEpoch && a.recordId == b.recordId && a.kindAndGen == b.kindAndGen &&
                                a.encodedStride == b.encodedStride && a.titleVa == b.titleVa;
                        };
                        {
                            std::unique_lock shareLock(
                                shareTables->contentLocks[contentSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                            if (publishEpochsCurrent()) {
                                auto& contentWays = shareTables->contentSets[contentSetIdx];
                                size_t contentWay = kWays, emptyWay = kWays, staleWay = kWays;
                                for (size_t w = 0u; w < kWays; ++w) {
                                    const auto& way = contentWays[w];
                                    auto* const candidate = way.lease;
                                    if (!candidate) { if (emptyWay == kWays) emptyWay = w; continue; }
                                    if (way.keyLo == digestLo && way.keyHi == digestHi && way.count == clampedCount) {
                                        contentWay = w;
                                        // Both recorders can have missed before either finished writing. A
                                        // matching published lease can replace this still-private snapshot.
                                        if (canCoalesce && !way.hasUnresolvedSlot &&
                                            candidate->UavShadows().empty() && candidate->PublishedUavBindings().empty() &&
                                            way.recordEvictEpoch == recEvictEpoch &&
                                            checkWayEpochs(way) == ShareEpochState::Current &&
                                            candidate->strides_.Get() == snapshot.strides_.Get() &&
                                            candidate->viewAddresses_.Get() == snapshot.viewAddresses_.Get() &&
                                            candidate->activeSlotKeys_ == snapshot.activeSlotKeys_ &&
                                            std::equal(candidate->activePendingRawPublications_.begin(),
                                                candidate->activePendingRawPublications_.end(),
                                                snapshot.activePendingRawPublications_.begin(),
                                                snapshot.activePendingRawPublications_.end(), samePublication) &&
                                            publishEpochsCurrent() && candidate->TryAddRef()) {
                                            published.Attach(candidate);
                                        }
                                        break;
                                    }
                                    if (staleWay == kWays && wayNeedsReplacement(way)) staleWay = w;
                                }
                                if (!published && contentWay == kWays) {
                                    contentWay = (emptyWay < kWays) ? emptyWay : (staleWay < kWays) ? staleWay
                                        : static_cast<size_t>(shareTables->contentNextWay[contentSetIdx]++ & (kWays - 1u));
                                    if (emptyWay == kWays && staleWay == kWays) {
                                        pool.shareDiag_.contentEvicts.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                }
                                if (!published) {
                                    const int32_t contentSlotId = static_cast<int32_t>(contentSetIdx * kWays + contentWay);
                                    if (contentWays[contentWay].lease &&
                                        contentWays[contentWay].lease->activeContentSlot_.load(std::memory_order_relaxed) == contentSlotId) {
                                        contentWays[contentWay].lease->activeContentSlot_.store(-1, std::memory_order_release);
                                    }
                                    contentWays[contentWay] = makeWay(digestLo, digestHi, false);
                                    snapshot.activeContentSlot_.store(contentSlotId, std::memory_order_release);
                                }
                            }
                        }
                        if (published && publishEpochsCurrent()) {
                            // Returning the duplicate slice can take the pool and active-share locks.
                            // No recorder has received the private handle yet.
                            publishTable(published->BaseIndex(), clampedCount);
                            *outLease = std::move(published);
                            pool.activeShareHits.fetch_add(1ull, std::memory_order_relaxed);
                            cpuMirrorStats_.srvTableReuseHits.fetch_add(1ull, std::memory_order_relaxed);
                            return hr;
                        }
                        {
                            std::unique_lock shareLock(
                                shareTables->srcLocks[srcSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
                            if (publishEpochsCurrent()) {
                                auto& srcWays = shareTables->srcSets[srcSetIdx];
                                size_t srcWay = kWays, emptyWay = kWays, staleWay = kWays;
                                for (size_t w = 0u; w < kWays; ++w) {
                                    const auto& way = srcWays[w];
                                    if (!way.lease) { if (emptyWay == kWays) emptyWay = w; continue; }
                                    // Exact-size readers need both bindings to remain discoverable.
                                    // Keep the source index hash so guarded PendingRaw prefixes still work.
                                    if (way.keyLo == uint64_t{index} && way.count == clampedCount &&
                                        way.keyHi == firstKeyMix && way.rawUavDwordMask == tailMask &&
                                        way.lease->activeSlotKeys_.size() >= clampedCount &&
                                        std::memcmp(way.lease->activeSlotKeys_.data(), slotKeys.data(),
                                                    static_cast<size_t>(clampedCount) * sizeof(DynamicTablePool::ActiveSlotKey)) == 0) {
                                        srcWay = w;
                                        break;
                                    }
                                    if (staleWay == kWays && wayNeedsReplacement(way)) staleWay = w;
                                }
                                if (srcWay == kWays) {
                                    if (emptyWay < kWays) srcWay = emptyWay;
                                    else if (staleWay < kWays) srcWay = staleWay;
                                    else {
                                        srcWay = static_cast<size_t>(shareTables->srcNextWay[srcSetIdx]++ & (kWays - 1u));
                                        pool.shareDiag_.srcEvicts.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                }
                                const int32_t srcSlotId = static_cast<int32_t>(srcSetIdx * kWays + srcWay);
                                if (srcWays[srcWay].lease &&
                                    srcWays[srcWay].lease->activeSrcSlot_.load(std::memory_order_relaxed) == srcSlotId) {
                                    srcWays[srcWay].lease->activeSrcSlot_.store(-1, std::memory_order_release);
                                }
                                srcWays[srcWay] = makeWay(uint64_t{index}, firstKeyMix, true);
                                snapshot.activeSrcSlot_.store(srcSlotId, std::memory_order_release);
                            }
                        }
                    }
                } catch (const std::bad_alloc&) {}
            }
        }
        return hr;
    };

    const auto syncDirectMirroredRange = [&](UINT syncCount,
                                             const PreRestagedCbvSlot* preRestagedCbvs,
                                             UINT preRestagedCbvCount,
                                             const CpuMirrorToken* snapshot = nullptr,
                                             UINT snapshotCount = 0u,
                                             bool rematerializeSnapshot = false) noexcept -> bool {
        if (inlineDirectCbvs.size() != 0u || !overflowDirectCbvs.empty()) clearPendingDirectCbvs();
        auto* const sigs = matchedHeap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
        const UINT sigCount = sigs ? matchedHeap->lastSyncedTokenSigCount_ : 0u;
        bool anySynced = false;
        const auto sync = [&](const CpuMirrorToken& tok, UINT relative) noexcept {
            const UINT slot = index + relative;
            const uint64_t current = (slot < sigCount) ? sigs[slot].load(std::memory_order_acquire) : 0ull;
            if (tok.magic != kCpuMirrorTokenMagic) {
                if (current != 0ull && SyncDirectMirroredSlot(*matchedHeap, slot, tok)) anySynced = true;
                return true;
            }
            const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
            if (const auto* pre = findPreRestagedCbv(preRestagedCbvs, preRestagedCbvCount, relative)) {
                if (!pre->valid) return true;
                const auto status = syncDirectPreRestagedCbv(
                    slot, *pre, pre->sig ? pre->sig : sig, pre->baseSig ? pre->baseSig : sig);
                anySynced |= (status == DirectCbvSyncStatus::Synced);
                return status != DirectCbvSyncStatus::Conflict;
            }
            const uint8_t slotState = matchedHeap->initialized_[slot].load(std::memory_order_acquire);
            const bool rematerialize = rematerializeSnapshot || requireFullSpan ||
                slotState == Heap::kSlotStateLazyPlaceholder || current == ComputeEvictedTokenSig(sig);
            if (IsTokenSigMatched(tok, sig, current) && (!rematerialize || slotState == Heap::kSlotStateNative)) {
                return true;
            }
            anySynced |= SyncDirectMirroredSlot(*matchedHeap, slot, tok, sig, 0ull, rematerialize);
            return true;
        };

        bool ok = true;
        UINT off = 0u;
        if (snapshot != nullptr && snapshotCount > 0u) {
            const UINT snapLen = (std::min)(snapshotCount, syncCount);
            for (UINT i = 0u; i < snapLen && ok; ++i) ok = sync(snapshot[i], i);
            off = snapLen;
        }
        if (ok && off < syncCount) {
            std::vector<CpuMirrorToken> chunk;
            try { chunk.resize((std::min)(UINT{128u}, syncCount - off)); }
            catch (const std::bad_alloc&) { ok = false; }
            while (ok && off < syncCount) {
                const UINT length = (std::min)(static_cast<UINT>(chunk.size()), syncCount - off);
                if (!ReadCpuMirrorTokenRange(*matchedHeap, index + off, length, chunk.data())) { ok = false; break; }
                for (UINT i = 0u; i < length && ok; ++i) ok = sync(chunk[i], off + i);
                off += length;
            }
        }
        if (anySynced) cpuMirrorStats_.tableSyncs.fetch_add(1ull, std::memory_order_relaxed);
        return ok;
    };

    const auto syncWideMirroredPrefix = [&](UINT syncCount) noexcept -> std::optional<HRESULT> {
        std::array<CpuMirrorToken, 64u> peekTokens{};
        std::array<PreRestagedCbvSlot, 64u> peekCbvs{};
        UINT tokenCount = 0u, cbvCount = 0u;
        bool directSafe = true;
        if (index > 0u && matchedHeap->dynamicPool_ && outLease) {
            const UINT count = descriptor_bridge_detail::AvailableTableSpan(
                index, (std::min)(clampedCount, static_cast<UINT>(peekTokens.size())),
                matchedHeap->cpuRanges_[0].count);
            if (count && ReadCpuMirrorTokenRange(*matchedHeap, index, count, peekTokens.data())) {
                tokenCount = count;
                bool hasCbv = false;
                for (UINT i = 0u; i < count; ++i) {
                    if (peekTokens[i].magic == kCpuMirrorTokenMagic) {
                        hasCbv |= IsRestageableCbvToken(peekTokens[i]);
                    }
                }
                directSafe = !hasCbv || (count <= syncCount && tryPrepareDirectCbvs(
                    peekTokens.data(), count, peekCbvs.data(),
                    static_cast<UINT>(peekCbvs.size()), cbvCount));
            }
        }
        if (directSafe && syncDirectMirroredRange(
                syncCount, peekCbvs.data(), cbvCount, peekTokens.data(), tokenCount)) {
            return std::nullopt;
        }
        if (!outLease) return recordResolveFailure("wide_direct_sync_failed", E_FAIL);
        // Full-span lease instead of a truncated prefix: progressive cap still
        // shrinks under pool pressure, counted below as a size anomaly.
        const UINT conflictSpan = clampedCount;
        UINT leasedCount = 0u;
        auto lease = leaseWithProgressiveCap(conflictSpan, leasedCount);
        if (!lease) return recordResolveFailure("wide_cbv_conflict_oom", E_OUTOFMEMORY);
        if (leasedCount < clampedCount) {
            cpuMirrorStats_.drawTableSizeAnomalies.fetch_add(1ull, std::memory_order_relaxed);
        }
        return populateMirroredLease(lease, leasedCount, peekTokens.data(), tokenCount,
            PreRestagedCbvView(peekCbvs.data(), cbvCount));
    };

    // The span check above already covers every requested half-view slot.
    if (!halfViewRelSlots.empty()) {
        const bool useMirror = cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ && matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken);
        CpuMirrorRecordStore* const mirrorStore =
            useMirror ? cpuMirrorStorePtr_.load(std::memory_order_acquire) : nullptr;
        bool needsHalfViewLease = false;
        bool allHalfSlotsVerifiedNoTwin = true;
        for (const uint32_t relIdx : halfViewRelSlots) {
            const UINT srcSlot = index + relIdx;
            bool slotNeedsTwin = false, slotVerified = false;
            if (useMirror && srcSlot < matchedHeap->cpuRanges_[0].count) {
                CpuMirrorToken tok{};
                const bool tokReadOk = ReadCpuMirrorSlotToken(*matchedHeap, srcSlot, tok);
                if (tokReadOk && tok.magic == kCpuMirrorTokenMagic) {
                    const uint8_t rawKind = UnpackKind(tok.kindAndGen);
                    CpuMirrorToken effTok = tok;
                    // Pending resolution already returns the resolved record;
                    // reuse it below instead of looking the same record up again.
                    std::shared_ptr<const MirrorViewRecord> resolvedRecord;
                    const bool tokValid = !IsPendingRawToken(tok) ||
                        (ResolvePendingRawToken(tok, true, effTok, nullptr, &resolvedRecord) &&
                         effTok.magic == kCpuMirrorTokenMagic);
                    if (rawKind == kCpuMirrorKindCbv) {
                        slotVerified = true;
                    } else if (tokValid && mirrorStore) {
                        const uint8_t kind = UnpackKind(effTok.kindAndGen);
                        const uint32_t gen = UnpackGen(effTok.kindAndGen);
                        if (gen != 0u && (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindUav ||
                                          kind == kCpuMirrorKindLazySrv || kind == kCpuMirrorKindLazyUav)) {
                            const auto rec = resolvedRecord
                                ? resolvedRecord
                                : mirrorStore->Lookup(effTok.view.recordId, gen);
                            if (rec && rec->kind == kind && !rec->useDefaultDesc) {
                                slotVerified = true;
                                if (kind == kCpuMirrorKindSrv || kind == kCpuMirrorKindLazySrv) {
                                    D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = rec->srv;
                                    slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                                } else {
                                    D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = rec->uav;
                                    slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                                }
                            }
                        } else if (kind == kCpuMirrorKindDeferredUmaTex) {
                            slotVerified = true;
                        }
                    }
                } else if (tokReadOk && tok.magic != kCpuMirrorTokenMagic &&
                           matchedHeap->initialized_[srcSlot].load(std::memory_order_acquire) == 0u) {
                    slotVerified = true;
                }
            }
            if (!slotNeedsTwin && matchedHeap->viewStripes_ &&
                matchedHeap->slotQuickKeys_[srcSlot].load(std::memory_order_acquire) != 0ull) {
                auto& stripe = matchedHeap->ViewStripe(srcSlot);
                std::lock_guard stripeLock(stripe.mutex);
                const auto found = stripe.views.find(srcSlot);
                if (found != stripe.views.end() && found->second && found->second->resource) {
                    slotVerified = true;
                    if (!found->second->unordered) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC probeSrv = found->second->srv;
                        slotNeedsTwin = TryReinterpretBufferSrvForHalfView(probeSrv);
                    } else {
                        D3D12_UNORDERED_ACCESS_VIEW_DESC probeUav = found->second->uav;
                        slotNeedsTwin = TryReinterpretBufferUavForHalfView(probeUav);
                    }
                }
            }
            if (slotNeedsTwin) {
                needsHalfViewLease = true;
            } else if (!slotVerified) {
                allHalfSlotsVerifiedNoTwin = false;
            }
        }
        if (!needsHalfViewLease && allHalfSlotsVerifiedNoTwin) effectiveHalfViewRelSlots = {};
        if (needsHalfViewLease) {
            if (!matchedHeap->dynamicPool_ || !outLease) return recordResolveFailure("half_view_no_lease", E_OUTOFMEMORY);
            if (clampedCount > matchedHeap->dynamicPool_->capacity) {
                return recordResolveFailure("half_view_span_too_large", E_OUTOFMEMORY);
            }
            if (useMirror && clampedCount <= kSmallMirroredTableMax) {
                std::array<CpuMirrorToken, kSmallMirroredTableMax> halfTokens{};
                if (ReadCpuMirrorTokenRange(*matchedHeap, index, clampedCount, halfTokens.data())) {
                    return resolveSmallMirroredLease(halfTokens.data(), nullptr, 0u, "half_view_lease_oom");
                }
            }
            ComPtr<DynamicTableLease> halfLease = LeaseDynamicViews(
                *matchedHeap, clampedCount, false, &allocationFailure, allowFallbackShrink);
            if (!halfLease) {
                failedPoolLeaseReq = allocationFailure.requested;
                return recordResolveFailure("half_view_lease_oom", E_OUTOFMEMORY, clampedCount);
            }
            if (useMirror) return populateMirroredLease(halfLease, clampedCount, nullptr, 0u);
            const UINT dynBase = halfLease->BaseIndex();
            bool anyNonZeroStride = false;
            std::vector<uint32_t> leaseStrides;
            uint64_t* halfMappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
            const ScarlettResourceAddressRegistry* const halfVaReg = resourceRegistry_.get();
            try {
                leaseStrides.resize(clampedCount, 0u);
                std::vector<std::shared_ptr<const NativeView>> slotViews(clampedCount);
                if (!snapshotNativeLease(*halfLease.Get(), leaseStrides, slotViews)) {
                    return recordResolveFailure("half_view_pending_native", E_PENDING, clampedCount);
                }
                if (!halfMappedVa &&
                    std::any_of(slotViews.begin(), slotViews.end(),
                        [](const std::shared_ptr<const NativeView>& view) { return view != nullptr; })) {
                    matchedHeap->AcquireLiveViewAddressBuffer(device_.Get(), resourceRegistry_.get());
                    halfMappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
                }
                // A half view can allocate a raw twin shadow. Its retained
                // source view is now immutable, so no source stripe is needed.
                for (UINT i = 0u; i < clampedCount; ++i) {
                    const auto& slotView = slotViews[i];
                    if (halfMappedVa && (dynBase + i) < Heap::kLiveViewAddressEntries) {
                        halfMappedVa[dynBase + i] = slotView ? ComputeNativeViewTitleVa(*slotView, halfVaReg) : 0ull;
                    }
                    UINT& strideVal = leaseStrides[i];
                    if (IsRelativeSlotHalfView(halfViewRelSlots, i) && slotView) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE dstSlot{
                            static_cast<SIZE_T>(matchedHeap->cpuRanges_[2].At(dynBase + i))};
                        (void)applyNativeHalfView(*slotView, dynBase + i, dstSlot, *halfLease.Get(), 0u,
                                                  strideVal, []() noexcept {});
                    }
                    if (strideVal != 0u) anyNonZeroStride = true;
                }
            } catch (const std::bad_alloc&) {
                return recordResolveFailure("half_view_bad_alloc", E_OUTOFMEMORY);
            }
            uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
            ID3D12Resource* strideRes = nullptr;
            if (!mapped && anyNonZeroStride) {
                strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
                mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
                if (!mapped) return recordResolveFailure("half_view_stride_buffer_oom", E_OUTOFMEMORY);
            }
            if (mapped && anyNonZeroStride) {
                halfLease->hasNonZeroStride_ = true;
                for (UINT i = 0u; i < clampedCount; ++i) {
                    const UINT dstSlot = dynBase + i;
                    if (dstSlot < Heap::kLiveStrideTableDwords) mapped[dstSlot] = leaseStrides[i];
                }
            }
            attachLeaseAuxBuffers(*halfLease.Get(), mapped, strideRes, halfMappedVa);
            return publishLease(halfLease);
        }
    }

    if (cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
        matchedHeap->mirrorXboxCpu_ &&
        matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        matchedHeap->cpuRanges_[0].increment >= sizeof(CpuMirrorToken)) {
        if (clampedCount > kSmallMirroredTableMax && requireFullSpan) {
            // A root-relative table may be relocated, even when every source slot is
            // direct-visible. Pinning only its CBVs cannot freeze its SRV/UAV slots.
            // Never publish a mutable direct table or a shortened prefix on pressure.
            if (!outLease) return recordResolveFailure("wide_exact_no_owner", E_INVALIDARG);
            if (auto lease = leaseExactTable(clampedCount)) {
                return populateMirroredLease(lease, clampedCount, nullptr, 0u);
            }
            return recordResolveFailure("wide_exact_oom", E_OUTOFMEMORY, clampedCount);
        }
        if (requireCbvSnapshot && clampedCount > kSmallMirroredTableMax) {
            if (!matchedHeap->dynamicPool_ || !outLease) {
                return recordResolveFailure("cbv_no_dynpool_overflow", E_OUTOFMEMORY);
            }
            if (clampedCount <= 1024u && index >= directLimit) {
                if (auto lease = leaseExactTable(clampedCount)) {
                    return populateMirroredLease(lease, clampedCount, nullptr, 0u);
                }
            }
            if (index < directLimit) {
                const UINT syncCount = (std::min)(clampedCount, directLimit - index);
                if (const auto result = syncWideMirroredPrefix(syncCount)) return *result;
                if (syncCount >= clampedCount) return returnDirectVisible(syncCount);
            }
            UINT leasedCount = 0u;
            if (auto lease = leaseWithProgressiveCap(clampedCount, leasedCount); lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return recordResolveFailure("cbv_wide_overflow_oom", E_OUTOFMEMORY);
        }
        if (clampedCount <= kSmallMirroredTableMax) {
            const bool overflowsDirect = (index >= directLimit || clampedCount > directLimit - index);
            // Isolate mirrored small root tables in fence-retained dynamic leases whenever a
            // dynamic pool is available so expanding DirectVisibleCount never allows per-frame
            // transient descriptor ring writes to overwrite in-flight GPU slots in place.
            const bool forceDynamicLease =
                matchedHeap->dynamicPool_ != nullptr && outLease != nullptr &&
                clampedCount <= matchedHeap->dynamicPool_->capacity;
            std::array<PreRestagedCbvSlot, DynamicTableLease::kMaxFastCbvSlots> fastPreCbvs{};
            UINT fastPreCbvCount = 0u;
            std::array<CpuMirrorToken, 64u> inlineTokens;
            std::vector<CpuMirrorToken> overflowTokens;
            CpuMirrorToken* tokenBuf = inlineTokens.data();
            UINT tokenBufCap = static_cast<UINT>(inlineTokens.size());
            // Overflow scratch is allocated only at the first fresh read
            // that needs it; the trusted pre-scanned path never writes it.
            const auto ensureOverflowTokenBuf = [&]() -> bool {
                if (tokenBufCap >= clampedCount) return true;
                try {
                    overflowTokens.resize(clampedCount);
                } catch (const std::bad_alloc&) {
                    return false;
                }
                tokenBuf = overflowTokens.data();
                tokenBufCap = clampedCount;
                return true;
            };
            bool tokensPreRead = false;
            bool fastMayUsePreScanned = false;
            // A caller-supplied stamp sampled before its token scan also
            // covers writes between that scan and this attempt.
            const TableMutationStamp preReadMutStamp = initialSnapshotStamp != nullptr
                ? *initialSnapshotStamp
                : matchedHeap->SnapshotTableMutationStamp(index, clampedCount);
            if ((overflowsDirect || forceDynamicLease) && effectiveHalfViewRelSlots.empty()) {
                // Without the caller's pre-scan stamp the span has no proof
                // against writes between the scan and this attempt; treat it
                // as unusable here and downstream, and fresh-read instead.
                // preReadMutStamp is then only an attempt-start stamp.
                fastMayUsePreScanned = initialSnapshotStamp != nullptr &&
                    halfViewRelSlots.empty() &&
                    preScannedTokens.size() >= clampedCount &&
                    matchedHeap->mirrorXboxCpu_ && matchedHeap->cpuRanges_[0].Valid() &&
                    index < matchedHeap->cpuRanges_[0].count &&
                    clampedCount <= matchedHeap->cpuRanges_[0].count - index;
                // Without a usable pre-scanned span, fast reuse may need a
                // fresh read; allocate only then. With one, the span itself
                // is the opt-in token source and no scratch is allocated.
                if (!fastMayUsePreScanned && !ensureOverflowTokenBuf()) {
                    return recordResolveFailure("small_tok_scratch_oom", E_OUTOFMEMORY);
                }
                // Share this attempt-start stamp with fast reuse instead of
                // sampling the same span again inside the lambda.
                if (const auto fastHr = tryFastReuseLeaseByMutationGen(
                        &fastPreCbvs, &fastPreCbvCount, tokenBuf, tokenBufCap, &tokensPreRead,
                        &preReadMutStamp, fastMayUsePreScanned)) {
                    return *fastHr;
                }
            }
            const RangeRoProof preReadRoProof =
                ((overflowsDirect || forceDynamicLease) && !tokensPreRead)
                    ? matchedHeap->SnapshotRangeRoProof(index, clampedCount)
                    : RangeRoProof{};
            // Downstream consumers take const tokens and only read them, so
            // the caller's span can be used directly when coverage is proven.
            // tokensPreRead with fastMayUsePreScanned means fast reuse compared
            // (but did not copy) that span; otherwise tokenBuf holds the fresh
            // read. Stamp/RoProof sampling above is unchanged.
            const CpuMirrorToken* effectiveTokens = tokenBuf;
            // Stamp sampled immediately before the caller's span is trusted
            // below; re-verified right after selection. A change discards
            // the snapshot in favour of the fresh read into tokenBuf.
            TableMutationStamp preScannedTrustStamp{};
            bool preScannedTrusted = false;
            if (!tokensPreRead) {
                // Same coverage and half-view gates as the Token Compare site:
                // a half-view attempt above may have materialized slots after
                // the caller's scan, and a short span must never satisfy a
                // clamped table. The fresh-read branch below ensures tokenBuf
                // capacity before writing into it.
                if (initialSnapshotStamp != nullptr && halfViewRelSlots.empty() &&
                    preScannedTokens.size() >= clampedCount &&
                    matchedHeap->cpuRanges_[0].Valid() &&
                    index < matchedHeap->cpuRanges_[0].count &&
                    clampedCount <= matchedHeap->cpuRanges_[0].count - index) {
                    preScannedTrustStamp = matchedHeap->SnapshotTableMutationStamp(index, clampedCount);
                    preScannedTrusted = true;
                    effectiveTokens = preScannedTokens.data();
                } else if (!ensureOverflowTokenBuf()) {
                    return recordResolveFailure("small_tok_scratch_oom", E_OUTOFMEMORY);
                } else if (!ReadCpuMirrorTokenRange(*matchedHeap, index, clampedCount, tokenBuf)) {
                    return recordResolveFailure("small_mirror_unreadable", E_FAIL);
                }
            } else if (fastMayUsePreScanned) {
                preScannedTrustStamp = matchedHeap->SnapshotTableMutationStamp(index, clampedCount);
                preScannedTrusted = true;
                effectiveTokens = preScannedTokens.data();
            }
            if (preScannedTrusted &&
                (matchedHeap->SnapshotTableMutationStamp(index, clampedCount) != preScannedTrustStamp ||
                 (initialSnapshotStamp != nullptr && preScannedTrustStamp != *initialSnapshotStamp))) {
                if (!ensureOverflowTokenBuf()) {
                    return recordResolveFailure("small_tok_scratch_oom", E_OUTOFMEMORY);
                }
                if (!ReadCpuMirrorTokenRange(*matchedHeap, index, clampedCount, tokenBuf)) {
                    return recordResolveFailure("small_mirror_unreadable", E_FAIL);
                }
                effectiveTokens = tokenBuf;
                preScannedTrusted = false;
            }
            if (overflowsDirect || forceDynamicLease) {
                return resolveSmallMirroredLease(
                    effectiveTokens,
                    fastPreCbvCount != 0u ? fastPreCbvs.data() : nullptr,
                    fastPreCbvCount,
                    overflowsDirect ? "small_overflow_oom" : "small_cbv_conflict_oom",
                    &preReadMutStamp, &preReadRoProof);
            }
            UINT cbvTokenCount = 0u;
            bool allNonCbvSlotsClean = true;
            for (UINT i = 0u; i < clampedCount; ++i) {
                if (effectiveTokens[i].magic == kCpuMirrorTokenMagic) {
                    if (UnpackKind(effectiveTokens[i].kindAndGen) == kCpuMirrorKindCbv &&
                        effectiveTokens[i].cbv.titleAddr != 0ull) ++cbvTokenCount;
                } else if (matchedHeap->slotQuickKeys_[index + i].load(std::memory_order_acquire) != 0ull) {
                    allNonCbvSlotsClean = false;
                }
            }
            const bool hasCbvToken = (cbvTokenCount != 0u);
            const bool needCbvCheck = hasCbvToken && !(requireFullSpan && !requireCbvSnapshot);
            const bool skipStripeCbvScan = allNonCbvSlotsClean && (!hasCbvToken || needCbvCheck);
            if (!needCbvCheck) {
                if (!syncDirectMirroredRange(clampedCount, nullptr, 0u, effectiveTokens, clampedCount, true)) {
                    return resolveSmallMirroredLease(effectiveTokens, nullptr, 0u, "small_cbv_conflict_oom");
                }
                return returnDirectVisible(clampedCount, skipStripeCbvScan);
            }
            std::array<PreRestagedCbvSlot, 8u> inlinePreCbvs{};
            std::vector<PreRestagedCbvSlot> overflowPreCbvs;
            PreRestagedCbvSlot* preCbvBuf = inlinePreCbvs.data();
            UINT preCbvCap = static_cast<UINT>(inlinePreCbvs.size());
            if (cbvTokenCount > preCbvCap) {
                try {
                    overflowPreCbvs.resize(64u);
                    preCbvBuf = overflowPreCbvs.data();
                    preCbvCap = static_cast<UINT>(overflowPreCbvs.size());
                } catch (const std::bad_alloc&) {
                    return recordResolveFailure("small_cbv_scratch_oom", E_OUTOFMEMORY);
                }
            }
            UINT smallPreCbvCount = 0u;
            const bool needsDynamicLease =
                !tryPrepareDirectCbvs(effectiveTokens, clampedCount, preCbvBuf, preCbvCap, smallPreCbvCount);
            if (needsDynamicLease) {
                return resolveSmallMirroredLease(effectiveTokens, preCbvBuf, smallPreCbvCount, "small_cbv_conflict_oom");
            }
            if (!syncDirectMirroredRange(clampedCount, preCbvBuf, smallPreCbvCount, effectiveTokens, clampedCount, true)) {
                return resolveSmallMirroredLease(effectiveTokens, preCbvBuf, smallPreCbvCount, "small_cbv_conflict_oom");
            }
            return returnDirectVisible(clampedCount, skipStripeCbvScan);
        } else if (index < directLimit) {
            const UINT syncCount = (std::min)(clampedCount, directLimit - index);
            if (const auto result = syncWideMirroredPrefix(syncCount)) return *result;
            const UINT poolCap = matchedHeap->dynamicPool_ ? matchedHeap->dynamicPool_->capacity : 0u;
            if (clampedCount <= syncCount || matchedHeap->dynamicPool_ == nullptr ||
                outLease == nullptr || requiredSpan > poolCap) {
                if (syncCount < clampedCount) {
                    cpuMirrorStats_.drawTableSizeAnomalies.fetch_add(1ull, std::memory_order_relaxed);
                }
                return returnDirectVisible(syncCount);
            }
            UINT leasedCount = 0u;
            if (auto lease = leaseWithProgressiveCap(clampedCount, leasedCount); lease && leasedCount > 0u) {
                return populateMirroredLease(lease, leasedCount, nullptr, 0u);
            }
            return returnDirectVisible(syncCount);
        } else if (matchedHeap->dynamicPool_ != nullptr && outLease != nullptr) {
            UINT leasedCount = 0u;
            auto lease = leaseWithProgressiveCap(clampedCount, leasedCount);
            if (!lease || leasedCount == 0u) return recordResolveFailure("wide_overflow_oom", E_OUTOFMEMORY);
            return populateMirroredLease(lease, leasedCount, nullptr, 0u);
        }
    }
    if (matchedHeap->type_ != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !matchedHeap->dynamicPool_) {
        if (index >= directLimit) return recordResolveFailure("nonmirror_no_dynpool_oob", E_INVALIDARG);
        const UINT directCount = (std::min)(clampedCount, directLimit - index);
        if (matchedHeap->type_ == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
            cpuCopyMirrorEnabled_.load(std::memory_order_acquire) &&
            matchedHeap->mirrorXboxCpu_ && matchedHeap->cpuRanges_[0].increment >= sizeof(SamplerMirrorToken)) {
            SyncDirectMirroredSamplerRange(*matchedHeap, index, directCount);
        }
        return returnDirectVisible(directCount);
    }
    if (index < directLimit && clampedCount <= directLimit - index) return returnDirectVisible(clampedCount);
    if (index < directLimit &&
        (clampedCount > matchedHeap->dynamicPool_->capacity ||
         (!requireFullSpan && clampedCount > 256u && (directLimit - index) >= 64u)) &&
        directLimit - index >= requiredSpan) {
        if (directLimit - index < clampedCount) {
            cpuMirrorStats_.drawTableSizeAnomalies.fetch_add(1ull, std::memory_order_relaxed);
        }
        return returnDirectVisible(directLimit - index);
    }
    if (!outLease) {
        return (index < directLimit) ? returnDirectVisible(directLimit - index)
                                     : recordResolveFailure("nonmirror_no_outlease_oob", E_INVALIDARG);
    }
    const bool nonMirrorFastReuseAllowed =
        !matchedHeap->mirrorXboxCpu_ &&
        clampedCount <= kSmallMirroredTableMax &&
        effectiveHalfViewRelSlots.empty() &&
        matchedHeap->dynamicPool_ != nullptr &&
        clampedCount <= matchedHeap->dynamicPool_->capacity &&
        matchedHeap->lazySrvCount_.load(std::memory_order_acquire) == 0u &&
        matchedHeap->lazyUavCount_.load(std::memory_order_acquire) == 0u &&
        matchedHeap->directTitleCbvCount_.load(std::memory_order_acquire) == 0u;
    if (nonMirrorFastReuseAllowed) {
        if (const auto fastHr = tryFastReuseLeaseByMutationGen()) {
            return *fastHr;
        }
    }
    const TableMutationStamp nonMirrorMutBefore = nonMirrorFastReuseAllowed
        ? matchedHeap->SnapshotTableMutationStamp(index, clampedCount) : TableMutationStamp{};
    const uint64_t nonMirrorEpochBefore = nonMirrorFastReuseAllowed ? DirectMirrorCacheEpoch() : 0ull;
    const uint64_t nonMirrorTopBefore = nonMirrorFastReuseAllowed
        ? vaTopologyEpoch_.load(std::memory_order_acquire) : 0ull;
    UINT leaseCount = 0u;
    ComPtr<DynamicTableLease> lease = leaseWithProgressiveCap(clampedCount, leaseCount);
    if (!lease || leaseCount == 0u) {
        return (index < directLimit) ? returnDirectVisible(directLimit - index)
                                     : recordResolveFailure("nonmirror_overflow_oom", E_OUTOFMEMORY);
    }
    if (sawWiderSourceLease) {
        cpuMirrorStats_.drawTableMismatchRebuilds.fetch_add(1ull, std::memory_order_relaxed);
    }
    const UINT dynBase = lease->BaseIndex();
    std::vector<uint32_t> leaseStrides;
    std::vector<std::shared_ptr<const NativeView>> slotViews;
    try {
        leaseStrides.resize(leaseCount);
        slotViews.resize(leaseCount);
        if (!snapshotNativeLease(*lease.Get(), leaseStrides, slotViews)) {
            return recordResolveFailure("overflow_pending_native", E_PENDING, leaseCount);
        }
    } catch (const std::bad_alloc&) {
        return recordResolveFailure("copy_bad_alloc", E_OUTOFMEMORY);
    }

    uint32_t* mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
    ID3D12Resource* strideRes = nullptr;
    const bool hasStride = std::any_of(leaseStrides.begin(), leaseStrides.end(),
        [](uint32_t stride) { return stride != 0u; });
    if (!mapped && hasStride) {
        strideRes = matchedHeap->AcquireLiveStrideBuffer(device_.Get());
        mapped = matchedHeap->liveStrideMapped_.load(std::memory_order_acquire);
        if (!mapped) return recordResolveFailure("overflow_stride_buffer_oom", E_OUTOFMEMORY);
    }
    uint64_t* mappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
    if (!mappedVa &&
        std::any_of(slotViews.begin(), slotViews.end(),
            [](const std::shared_ptr<const NativeView>& view) { return view != nullptr; })) {
        matchedHeap->AcquireLiveViewAddressBuffer(device_.Get(), resourceRegistry_.get());
        mappedVa = matchedHeap->liveViewAddressMapped_.load(std::memory_order_acquire);
    }
    if (mappedVa) {
        const ScarlettResourceAddressRegistry* const snapshotVaReg = resourceRegistry_.get();
        for (UINT i = 0u; i < leaseCount; ++i) {
            const UINT dstSlot = dynBase + i;
            if (dstSlot < Heap::kLiveViewAddressEntries) {
                mappedVa[dstSlot] = slotViews[i] ? ComputeNativeViewTitleVa(*slotViews[i], snapshotVaReg) : 0ull;
            }
        }
    }
    if (mapped) {
        for (UINT i = 0u; i < leaseCount; ++i) {
            const UINT dstSlot = dynBase + i;
            if (dstSlot < Heap::kLiveStrideTableDwords) mapped[dstSlot] = leaseStrides[i];
        }
        lease->hasNonZeroStride_ = hasStride;
    }
    attachLeaseAuxBuffers(*lease.Get(), mapped, strideRes, mappedVa);
    const HRESULT pubHr = publishLease(lease);
    if (SUCCEEDED(pubHr) && nonMirrorFastReuseAllowed && leaseCount == clampedCount && *outLease &&
        matchedHeap->SnapshotTableMutationStamp(index, clampedCount) == nonMirrorMutBefore &&
        DirectMirrorCacheEpoch() == nonMirrorEpochBefore &&
        matchedHeap->lazySrvCount_.load(std::memory_order_acquire) == 0u &&
        matchedHeap->lazyUavCount_.load(std::memory_order_acquire) == 0u &&
        matchedHeap->directTitleCbvCount_.load(std::memory_order_acquire) == 0u) {
        auto& pool = *matchedHeap->dynamicPool_;
        if (auto* const shareTables = pool.EnsureActiveShareTables()) {
            auto& snapshot = *outLease->Get();
            const size_t srcSetIdx =
                static_cast<size_t>(SplitMix64(uint64_t{index})) & (DynamicTablePool::kActiveSrcSets - 1u);
            constexpr size_t kWays = DynamicTablePool::kActiveWays;
            std::unique_lock shareLock(
                shareTables->srcLocks[srcSetIdx & (DynamicTablePool::kActiveShareLockShards - 1u)].lock);
            if (matchedHeap->SnapshotTableMutationStamp(index, clampedCount) == nonMirrorMutBefore &&
                DirectMirrorCacheEpoch() == nonMirrorEpochBefore) {
                auto& srcWays = shareTables->srcSets[srcSetIdx];
                size_t srcWay = kWays, emptyWay = kWays;
                for (size_t w = 0u; w < kWays; ++w) {
                    if (!srcWays[w].lease) { if (emptyWay == kWays) emptyWay = w; continue; }
                    if (srcWays[w].keyLo == uint64_t{index} && srcWays[w].count == clampedCount &&
                        srcWays[w].rawUavDwordMask == tailMask) {
                        srcWay = w;
                        break;
                    }
                }
                if (srcWay == kWays) {
                    srcWay = (emptyWay < kWays)
                        ? emptyWay
                        : static_cast<size_t>(shareTables->srcNextWay[srcSetIdx]++ & (kWays - 1u));
                }
                const int32_t srcSlotId = static_cast<int32_t>(srcSetIdx * kWays + srcWay);
                if (srcWays[srcWay].lease &&
                    srcWays[srcWay].lease->activeSrcSlot_.load(std::memory_order_relaxed) == srcSlotId) {
                    srcWays[srcWay].lease->activeSrcSlot_.store(-1, std::memory_order_release);
                }
                RangeRoProof nonMirrorRoProof{};
                nonMirrorRoProof.valid = 2u;
                srcWays[srcWay] = DynamicTablePool::ActiveTableWay{
                    &snapshot, uint64_t{index}, 0ull, nonMirrorEpochBefore, 0ull, 0ull, 0ull, 0ull, nonMirrorTopBefore,
                    nonMirrorMutBefore, nonMirrorRoProof,
                    clampedCount, snapshot.maxUavShadowRelSlot_, 0u, tailMask,
                    /*hasNonTokenSlot=*/true, /*hasViewRecord=*/false, /*hasPendingRaw=*/false,
                    /*hasLazySlot=*/false, /*hasDeferredUmaTex=*/false, snapshot.HasUnresolvedSlot(),
                    /*hasHalfView=*/false, /*hasTitleBackedCbv=*/false, /*fastReuseEligible=*/true,
                    /*fastReuseUsesTokenCmp=*/false};
                snapshot.activeSrcSlot_.store(srcSlotId, std::memory_order_release);
            }
        }
    }
    return pubHr;
}

UINT ScarlettDescriptorBridge::RefreshDirectTitleCbvsLocked(Heap& heap) const noexcept
try
{
    if (!device_ || !heap.viewStripes_) {
        return 0u;
    }
    // Lightweight TLS skip cache for pages recently observed in RO backed-off cooldown,
    // avoiding repeated QueryPageState / GetTickCount64 / readyPages sorting on every submit.
    struct RoBackedOffSkipCache {
        enum : size_t { kSlots = 256u, kMask = kSlots - 1u };
        struct Slot { uint64_t page64k = 0ull; uint64_t untilTick = 0ull; };
        std::array<Slot, kSlots> slots{};
        bool IsSkipped(uint64_t page64k, uint64_t nowTick) const noexcept {
            const auto& s = slots[static_cast<size_t>(((page64k >> 16u) * 0x9E3779B97F4A7C15ull) >> 56u) & kMask];
            return s.page64k == page64k && nowTick < s.untilTick;
        }
        void MarkSkipped(uint64_t page64k, uint64_t untilTick) noexcept {
            auto& s = slots[static_cast<size_t>(((page64k >> 16u) * 0x9E3779B97F4A7C15ull) >> 56u) & kMask];
            s.page64k = page64k;
            s.untilTick = untilTick;
        }
    };
    static thread_local RoBackedOffSkipCache tlsCbvBackedOffSkip{};
    if (heap.directTitleCbvCount_.load(std::memory_order_acquire) == 0u) {
        if (heap.cbvRoActiveFlag_.load(std::memory_order_acquire) != 0u) {
            std::lock_guard<std::mutex> cbvLock(heap.cbvRoMutex_);
            heap.DisarmCbvRoGuardLocked();
        }
        return 0u;
    }
    const UINT directSlots = heap.DirectVisibleCount();
    if (directSlots == 0u) return 0u;

    const bool profOn = PhaseProfileRuntimeEnabled();
    const bool roEnabled = ScarlettReadOnlyPageGuard::IsEnabled();
    auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
    const uint64_t curTopoEpoch = heap.directTitleCbvTopologyEpoch_.load(std::memory_order_acquire);
    const uint64_t curXmemGen = mapped_identity::MappingGeneration();

    std::lock_guard<std::mutex> cbvLock(heap.cbvRoMutex_);

    const uint64_t preLoopFaultSeq = roEnabled ? roGuard.CurrentFaultLogSeq() : 0ull;
    uint64_t obsFaultSeq = heap.cbvRoLastFaultSeq_;
    bool noCbvFault = true;
    std::array<uint64_t, 64u> cbvFaultPages{};
    size_t cbvFaultCount = 0u;
    bool exactCbvFaults = false;
    if (roEnabled && heap.cbvRoArmedCount_ > 0ull && heap.cbvRoFirstArmedPage_ != 0ull) {
        exactCbvFaults = roGuard.CollectFaultPagesOverlapRangesSince(
            heap.cbvRoLastFaultSeq_,
            heap.cbvRoFirstArmedPage_, heap.cbvRoLastArmedPage_,
            heap.cbvRoPeerFirstPage_, heap.cbvRoPeerLastPage_,
            cbvFaultPages, cbvFaultCount, &obsFaultSeq);
        noCbvFault = exactCbvFaults && (cbvFaultCount == 0u);
    }

    // Ultra-fast O(1) exit: all direct title CBVs sit on armed clean RO-guarded 64 KiB pages,
    // topology is unchanged, XMem mapping generation is unchanged, and zero VEH faults occurred.
    if (roEnabled &&
        noCbvFault &&
        heap.cbvSlotCacheTopologyEpoch_ == curTopoEpoch &&
        !heap.cbvSlotCache_.empty() &&
        heap.cbvUnarmedSlotIndices_.empty() &&
        heap.cbvRoArmedCount_ > 0ull &&
        (curXmemGen == 0ull || heap.cbvRoVerifiedXmemGen_ >= curXmemGen)) {
        const uint64_t nextSeq = (std::max)(preLoopFaultSeq, obsFaultSeq);
        if (nextSeq > heap.cbvRoLastFaultSeq_) {
            heap.cbvRoLastFaultSeq_ = nextSeq;
        }
        if (profOn) {
            cpuMirrorStats_.xrayMirrorCbvRoSkips.fetch_add(
                static_cast<UINT64>(heap.cbvSlotCache_.size()), std::memory_order_relaxed);
        }
        return 0u;
    }

    // Only rebuild the 32-stripe CBV slot cache on actual descriptor topology changes
    // (or when armed XMem verification / unarmed alias check below detects a real remap
    // of a live CBV backing page). Unrelated streaming XMem bumps no longer trigger a
    // full 32-stripe rebuild.
    bool needRebuildCache = (heap.cbvSlotCacheTopologyEpoch_ != curTopoEpoch);
    bool anyArmStateChanged = false;

    // Revalidate armed XMem CBV backing pages when XMem mapping generation advances:
    // check lock-free RO-guard slot + inline per-block section-chunk epoch first so
    // unrelated texture streaming mappingGen bumps never acquire XMem or cache SRWLocks,
    // falling back to batched contiguous XMem verification only for cold or touched sections.
    if (roEnabled && heap.cbvRoXmemArmedCount_ > 0ull && curXmemGen != 0ull &&
        heap.cbvRoVerifiedXmemGen_ < curXmemGen) {
        static thread_local std::vector<uint64_t> xmemCheckPages;
        xmemCheckPages.clear();
        for (auto& kv : heap.cbvRoPages_) {
            auto& blk = kv.second;
            if (blk.armed != 1u || blk.physicalId == 0ull || blk.observedGlobalMapGen >= curXmemGen) {
                continue;
            }
            const bool roSlotsStillClean =
                roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                (blk.peerPage == 0ull || roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
            if (!roSlotsStillClean) {
                blk.armed = 0u;
                blk.quietStreak = 0u;
                blk.ClearSecEpoch();
                anyArmStateChanged = true;
                needRebuildCache = true;
                continue;
            }
            if (IsRoBlockInlineSecEpochUnchanged(blk)) {
                blk.observedGlobalMapGen = curXmemGen;
                continue;
            }
            if (blk.secEpochSlotId != 0u) {
                blk.ClearSecEpoch();
            }
            xmemCheckPages.push_back(kv.first);
        }
        if (xmemCheckPages.size() > 1u) {
            std::sort(xmemCheckPages.begin(), xmemCheckPages.end());
        }
        constexpr size_t kCheckBatchMax = ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
        std::array<ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock, kCheckBatchMax> chkBatch{};
        std::array<uint8_t, kCheckBatchMax> chkStillClean{};
        std::array<uint64_t, kCheckBatchMax> chkNewGen{};
        for (size_t pi = 0u; pi < xmemCheckPages.size(); ) {
            const auto headIt = heap.cbvRoPages_.find(xmemCheckPages[pi]);
            if (headIt == heap.cbvRoPages_.end()) {
                ++pi;
                continue;
            }
            auto& blk = headIt->second;
            const bool headBatch =
                ((blk.aliasCount == 1u && blk.peerPage == 0ull) ||
                 (blk.aliasCount == 2u && blk.peerPage >= 0x10000ull)) &&
                blk.aliasSetHash != 0ull;
            if (headBatch) {
                size_t runLen = 0u;
                const uint64_t runStart = blk.primaryPage;
                while (pi + runLen < xmemCheckPages.size() && runLen < kCheckBatchMax) {
                    const uint64_t expectedPg = runStart + (uint64_t{runLen} << 16u);
                    if (xmemCheckPages[pi + runLen] != expectedPg) {
                        break;
                    }
                    const auto nit = heap.cbvRoPages_.find(expectedPg);
                    if (nit == heap.cbvRoPages_.end()) {
                        break;
                    }
                    const auto& nb = nit->second;
                    const bool nbBatch =
                        ((nb.aliasCount == 1u && nb.peerPage == 0ull) ||
                         (nb.aliasCount == 2u && nb.peerPage >= 0x10000ull)) &&
                        nb.aliasSetHash != 0ull;
                    if (nb.armed != 1u || nb.physicalId == 0ull || !nbBatch ||
                        nb.observedGlobalMapGen >= curXmemGen || nb.primaryPage != expectedPg) {
                        break;
                    }
                    chkBatch[runLen] = ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock{
                        nb.primaryPage, nb.pfnSlot, nb.roEpoch,
                        nb.physicalId, nb.sectionMapEpoch, nb.aliasSetHash,
                        nb.observedGlobalMapGen, nb.peerPage, static_cast<uint32_t>(nb.aliasCount)};
                    ++runLen;
                }
                if (runLen >= 2u) {
                    const size_t checked = roGuard.VerifyContiguousXmemSingleAliasRunClean(
                        std::span<const ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock>(
                            chkBatch.data(), runLen),
                        curXmemGen,
                        std::span<uint8_t>(chkStillClean.data(), runLen),
                        std::span<uint64_t>(chkNewGen.data(), runLen));
                    bool allBatchClean = (checked == runLen);
                    bool anyNeedsSecQuery = false;
                    uint64_t uniformBatchGen = (runLen > 0u) ? chkNewGen[0] : 0ull;
                    for (size_t k = 0u; k < runLen; ++k) {
                        const auto nit = heap.cbvRoPages_.find(xmemCheckPages[pi + k]);
                        if (nit == heap.cbvRoPages_.end()) {
                            allBatchClean = false;
                            continue;
                        }
                        auto& nb = nit->second;
                        if (k < checked && chkStillClean[k] != 0u) {
                            if (chkNewGen[k] > nb.observedGlobalMapGen) {
                                nb.observedGlobalMapGen = chkNewGen[k];
                            }
                            if (chkNewGen[k] != uniformBatchGen) {
                                uniformBatchGen = 0ull;
                            }
                            if (nb.secEpochQueryFailed == 0u) {
                                anyNeedsSecQuery = true;
                            }
                        } else {
                            allBatchClean = false;
                            nb.armed = 0u;
                            nb.quietStreak = 0u;
                            nb.ClearSecEpoch();
                            anyArmStateChanged = true;
                            needRebuildCache = true;
                        }
                    }
                    MirrorXMemSectionRangeEpoch bulkTok{};
                    const bool haveBulkTok =
                        allBatchClean && anyNeedsSecQuery && uniformBatchGen != 0ull &&
                        QueryMirrorXMemSectionRangeEpoch(runStart, uint64_t{runLen} << 16u, bulkTok) &&
                        bulkTok.chunkCount >= 1u && bulkTok.mappingGen == uniformBatchGen;
                    for (size_t k = 0u; k < runLen; ++k) {
                        if (k >= checked || chkStillClean[k] == 0u) continue;
                        const auto nit = heap.cbvRoPages_.find(xmemCheckPages[pi + k]);
                        if (nit == heap.cbvRoPages_.end()) continue;
                        auto& nb = nit->second;
                        if (haveBulkTok) {
                            StoreRoBlockInlineSecEpoch(nb, bulkTok);
                        } else if (nb.secEpochQueryFailed == 0u) {
                            nb.secEpochQueryFailed = 1u;
                        }
                    }
                    pi += runLen;
                    continue;
                }
            }
            uint64_t obsGen = blk.observedGlobalMapGen;
            const bool clean = roGuard.IsXmemMappedPageStillClean(
                blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                blk.physicalId, blk.sectionMapEpoch,
                static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen);
            if (clean) {
                if (obsGen > blk.observedGlobalMapGen) {
                    blk.observedGlobalMapGen = obsGen;
                }
            } else {
                blk.armed = 0u;
                blk.quietStreak = 0u;
                blk.ClearSecEpoch();
                anyArmStateChanged = true;
                needRebuildCache = true;
            }
            ++pi;
        }
        xmemCheckPages.clear();
        heap.cbvRoVerifiedXmemGen_ = curXmemGen;
    } else if (roEnabled && heap.cbvRoXmemArmedCount_ == 0ull && curXmemGen != 0ull &&
               heap.cbvRoVerifiedXmemGen_ < curXmemGen) {
        heap.cbvRoVerifiedXmemGen_ = curXmemGen;
    }

    // When XMem mapping generation advanced without a descriptor topology change,
    // armed CBV pages were already validated above; refresh only the small unarmed
    // slot list in-place (rebuilding the full 32-stripe cache only if an unarmed
    // CBV's backing page actually moved).
    if (!needRebuildCache && curXmemGen != 0ull && heap.cbvSlotCacheXmemGen_ != curXmemGen) {
        constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        for (UINT idx : heap.cbvUnarmedSlotIndices_) {
            auto& e = heap.cbvSlotCache_[idx];
            const UINT copySize = (std::min)(e.titleSize, kMaxCbvBytes);
            UINT64 effStart = e.titleAddr;
            uint8_t nextUnreadable = e.unreadable;
            srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
            if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(
                    e.titleAddr, /*allow4kLookup=*/true, pgRes)) {
                if (pgRes.state == MEM_RESERVE) {
                    nextUnreadable = 1u;
                } else {
                    nextUnreadable = 0u;
                    if (pgRes.state == MEM_COMMIT) {
                        const UINT64 resolved = static_cast<UINT64>(
                            static_cast<INT64>(e.titleAddr) + pgRes.cpuDelta);
                        if (resolved >= 0x10000ull) {
                            effStart = resolved;
                        }
                    }
                }
            } else {
                const UINT64 translated = srv_backing::TranslateScarlettUmaAliasCached(e.titleAddr);
                if (translated >= 0x10000ull) {
                    effStart = translated;
                }
            }
            const UINT64 effEnd = (effStart <= UINT64_MAX - copySize)
                ? (effStart + UINT64{copySize} - 1ull) : effStart;
            const uint64_t p0 = (effStart >= 0x10000ull) ? (effStart & ~0xFFFFull) : 0ull;
            const uint64_t p1 = (effEnd >= 0x10000ull) ? (effEnd & ~0xFFFFull) : 0ull;
            if (p0 != e.cpuPage0 || p1 != e.cpuPage1) {
                needRebuildCache = true;
                break;
            }
            e.cpuAddr = (e.singlePage != 0u && effStart >= 0x10000ull) ? effStart : 0ull;
            e.unreadable = nextUnreadable;
        }
        if (!needRebuildCache) {
            heap.cbvSlotCacheXmemGen_ = curXmemGen;
        }
    }

    // Rebuild flat CBV slot cache & prune stale backing pages ONLY on topology/remap change.
    if (needRebuildCache) {
        if (profOn) {
            cpuMirrorStats_.xrayMirrorCbvRebuilds.fetch_add(1ull, std::memory_order_relaxed);
        }
        constexpr UINT kMaxCbvBytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        heap.cbvSlotCache_.clear();
        static thread_local std::unordered_set<uint64_t> activePages;
        activePages.clear();
        for (UINT s = 0u; s < kNativeViewStripeCount; ++s) {
            auto& stripe = heap.viewStripes_[s];
            const uint32_t expectedCbvs = stripe.titleCbvCount.load(std::memory_order_acquire);
            if (expectedCbvs == 0u) continue;
            std::lock_guard<std::recursive_mutex> stripeLock(stripe.mutex);
            const uint32_t lockedCbvs = stripe.titleCbvCount.load(std::memory_order_relaxed);
            if (lockedCbvs == 0u) continue;
            const auto addView = [&](UINT slot, const NativeView& v) {
                if (slot >= directSlots || !v.cbvSnapshot || v.cbvTitleAddr == 0ull || v.cbvTitleSize == 0u) {
                    return;
                }
                const UINT copySize = (std::min)(v.cbvTitleSize, kMaxCbvBytes);
                UINT64 effStart = v.cbvTitleAddr;
                uint8_t unreadable = 0u;
                srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
                if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(
                        v.cbvTitleAddr, /*allow4kLookup=*/true, pgRes)) {
                    if (pgRes.state == MEM_RESERVE) {
                        unreadable = 1u;
                    } else if (pgRes.state == MEM_COMMIT) {
                        const UINT64 resolved = static_cast<UINT64>(
                            static_cast<INT64>(v.cbvTitleAddr) + pgRes.cpuDelta);
                        if (resolved >= 0x10000ull) {
                            effStart = resolved;
                        }
                    }
                } else {
                    const UINT64 translated = srv_backing::TranslateScarlettUmaAliasCached(v.cbvTitleAddr);
                    if (translated >= 0x10000ull) {
                        effStart = translated;
                    }
                }
                const UINT64 effEnd = (effStart <= UINT64_MAX - copySize)
                    ? (effStart + UINT64{copySize} - 1ull) : effStart;
                const uint64_t p0 = (effStart >= 0x10000ull) ? (effStart & ~0xFFFFull) : 0ull;
                const uint64_t p1 = (effEnd >= 0x10000ull) ? (effEnd & ~0xFFFFull) : 0ull;
                Heap::DirectCbvCacheEntry e{};
                e.slot = slot;
                e.titleAddr = v.cbvTitleAddr;
                e.titleSize = v.cbvTitleSize;
                e.prevHash = v.cbvContentHash;
                e.cpuPage0 = p0;
                e.cpuPage1 = p1;
                e.singlePage = (p0 != 0ull && p0 == p1) ? 1u : 0u;
                e.multiPage = (p0 != 0ull && p1 > p0 + 0x10000ull) ? 1u : 0u;
                e.unreadable = unreadable;
                e.cpuAddr = (e.singlePage != 0u && effStart >= 0x10000ull) ? effStart : 0ull;
                heap.cbvSlotCache_.push_back(e);
                if (p0 >= 0x10000ull) activePages.insert(p0);
                if (p1 >= 0x10000ull && p1 != p0 && e.multiPage == 0u) activePages.insert(p1);
            };
            if (stripe.titleCbvSlots.size() == lockedCbvs) {
                for (UINT slot : stripe.titleCbvSlots) {
                    const auto it = stripe.views.find(slot);
                    if (it != stripe.views.end() && it->second) {
                        addView(slot, *it->second);
                    }
                }
            } else {
                for (const auto& kv : stripe.views) {
                    if (kv.second) {
                        addView(kv.first, *kv.second);
                    }
                }
            }
        }
        // Disarm & erase backing pages no longer referenced by any live direct title CBV.
        for (auto it = heap.cbvRoPages_.begin(); it != heap.cbvRoPages_.end(); ) {
            if (activePages.find(it->first) == activePages.end()) {
                auto& blk = it->second;
                if (blk.armed != 0u && roEnabled) {
                    if (blk.primaryPage >= 0x10000ull) roGuard.DisarmRange(blk.primaryPage, 65536ull);
                    if (blk.peerPage >= 0x10000ull && blk.peerPage != blk.primaryPage) {
                        roGuard.DisarmRange(blk.peerPage, 65536ull);
                    }
                    anyArmStateChanged = true;
                }
                it = heap.cbvRoPages_.erase(it);
            } else {
                ++it;
            }
        }
        for (uint64_t pg : activePages) {
            auto [it, inserted] = heap.cbvRoPages_.try_emplace(pg, Heap::MirrorRoBlockState{});
            if (inserted) {
                it->second.primaryPage = pg;
            }
        }
        activePages.clear();
        if (heap.cbvSlotCache_.size() > 1u) {
            std::sort(heap.cbvSlotCache_.begin(), heap.cbvSlotCache_.end(),
                [](const Heap::DirectCbvCacheEntry& ea, const Heap::DirectCbvCacheEntry& eb) noexcept {
                    if (ea.cpuPage0 != eb.cpuPage0) return ea.cpuPage0 < eb.cpuPage0;
                    if (ea.titleAddr != eb.titleAddr) return ea.titleAddr < eb.titleAddr;
                    return ea.titleSize < eb.titleSize;
                });
        }
        heap.cbvSlotCacheTopologyEpoch_ = curTopoEpoch;
        heap.cbvSlotCacheXmemGen_ = curXmemGen;
        if (heap.cbvRoLastFaultSeq_ == 0ull && roEnabled) {
            heap.cbvRoLastFaultSeq_ = preLoopFaultSeq;
        }
        if (heap.cbvRoVerifiedXmemGen_ == 0ull) {
            heap.cbvRoVerifiedXmemGen_ = curXmemGen;
        }
        heap.cbvRoActiveFlag_.store(heap.cbvRoPages_.empty() ? 0u : 1u, std::memory_order_release);
        anyArmStateChanged = true;
    }

    if (heap.cbvSlotCache_.empty()) {
        return 0u;
    }

    // If a VEH fault overlapped armed CBV backing pages, disarm ONLY the exact faulted
    // page(s) via CollectFaultPagesOverlapRangesSince (zero VirtualQuery syscalls!) and
    // fall back to full IsPrivatePageStillClean scan only on ring wrap/wildcard/overflow.
    if (roEnabled && !noCbvFault && heap.cbvRoArmedCount_ > 0ull) {
        if (exactCbvFaults) {
            for (size_t fi = 0u; fi < cbvFaultCount; ++fi) {
                const uint64_t fPage = cbvFaultPages[fi];
                if (auto it = heap.cbvRoPages_.find(fPage);
                    it != heap.cbvRoPages_.end() && it->second.armed != 0u) {
                    it->second.armed = 0u;
                    it->second.quietStreak = 0u;
                    it->second.ClearSecEpoch();
                    if (it->second.faultBackoff < 4u) ++it->second.faultBackoff;
                    anyArmStateChanged = true;
                }
                if (heap.cbvRoPeerFirstPage_ != 0ull &&
                    fPage >= heap.cbvRoPeerFirstPage_ && fPage <= heap.cbvRoPeerLastPage_) {
                    for (auto& kv : heap.cbvRoPages_) {
                        if (kv.second.armed != 0u && kv.second.peerPage == fPage) {
                            kv.second.armed = 0u;
                            kv.second.quietStreak = 0u;
                            kv.second.ClearSecEpoch();
                            if (kv.second.faultBackoff < 4u) ++kv.second.faultBackoff;
                            anyArmStateChanged = true;
                        }
                    }
                }
            }
        } else {
            for (auto& kv : heap.cbvRoPages_) {
                auto& blk = kv.second;
                if (blk.armed == 0u) continue;
                const bool stillArmed = (blk.armed == 2u)
                    ? roGuard.IsPrivatePageStillClean(blk.primaryPage, blk.privateAllocBase, blk.roEpoch)
                    : (roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                       (blk.peerPage == 0ull ||
                        roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch)));
                if (!stillArmed) {
                    blk.armed = 0u;
                    blk.quietStreak = 0u;
                    blk.ClearSecEpoch();
                    if (blk.faultBackoff < 4u) {
                        ++blk.faultBackoff;
                    }
                    anyArmStateChanged = true;
                }
            }
        }
    }

    const auto isSlotCoveredArmed = [&](const Heap::DirectCbvCacheEntry& e) noexcept -> bool {
        if (!roEnabled || e.multiPage != 0u || e.cpuPage0 < 0x10000ull) {
            return false;
        }
        const auto it0 = heap.cbvRoPages_.find(e.cpuPage0);
        if (it0 == heap.cbvRoPages_.end() || it0->second.armed == 0u) {
            return false;
        }
        if (e.singlePage != 0u) {
            return true;
        }
        if (e.cpuPage1 < 0x10000ull) {
            return false;
        }
        const auto it1 = heap.cbvRoPages_.find(e.cpuPage1);
        return it1 != heap.cbvRoPages_.end() && it1->second.armed != 0u;
    };

    // cbvSlotCache_ is pre-sorted by (cpuPage0, titleAddr, titleSize) on rebuild,
    // so appending unarmed indices preserves sorted order in O(N) without std::sort.
    const auto rebuildUnarmedSlotIndices = [&]() {
        heap.cbvUnarmedSlotIndices_.clear();
        for (UINT idx = 0u; idx < static_cast<UINT>(heap.cbvSlotCache_.size()); ++idx) {
            if (!isSlotCoveredArmed(heap.cbvSlotCache_[idx])) {
                heap.cbvUnarmedSlotIndices_.push_back(idx);
            }
        }
    };
    if (anyArmStateChanged) {
        rebuildUnarmedSlotIndices();
    }

    const UINT64 roSkippedSlots = static_cast<UINT64>(
        heap.cbvSlotCache_.size() - heap.cbvUnarmedSlotIndices_.size());

    // Zero-allocation generation-stamped open-addressed CBV hash memo + flat mutated-page list.
    struct CbvMemoSlot {
        uint64_t gen = 0ull;
        UINT64 addr = 0ull;
        UINT size = 0u;
        uint64_t hash = 0ull;
    };
    struct CbvMemoTable {
        enum : size_t {
            kSlots = 4096u,
            kMask = kSlots - 1u
        };
        uint64_t gen = 1ull;
        std::array<CbvMemoSlot, kSlots> slots{};
        void BeginPass() noexcept {
            ++gen;
            if (gen == 0ull) {
                for (auto& s : slots) s.gen = 0ull;
                gen = 1ull;
            }
        }
        bool Find(UINT64 addr, UINT size, uint64_t& outHash) const noexcept {
            const size_t h = static_cast<size_t>(SplitMix64(addr ^ (uint64_t{size} << 48u)));
            for (size_t probe = 0u; probe < 8u; ++probe) {
                const auto& s = slots[(h + probe) & kMask];
                if (s.gen != gen) return false;
                if (s.addr == addr && s.size == size) {
                    outHash = s.hash;
                    return true;
                }
            }
            return false;
        }
        void Insert(UINT64 addr, UINT size, uint64_t hash) noexcept {
            const size_t h = static_cast<size_t>(SplitMix64(addr ^ (uint64_t{size} << 48u)));
            for (size_t probe = 0u; probe < 8u; ++probe) {
                auto& s = slots[(h + probe) & kMask];
                if (s.gen != gen || (s.addr == addr && s.size == size)) {
                    s.gen = gen;
                    s.addr = addr;
                    s.size = size;
                    s.hash = hash;
                    return;
                }
            }
            auto& victim = slots[h & kMask];
            victim.gen = gen;
            victim.addr = addr;
            victim.size = size;
            victim.hash = hash;
        }
    };
    static thread_local std::unique_ptr<CbvMemoTable> tlsCbvMemo;
    if (!tlsCbvMemo) {
        tlsCbvMemo.reset(new (std::nothrow) CbvMemoTable());
    }
    if (tlsCbvMemo) {
        tlsCbvMemo->BeginPass();
    }
    static thread_local std::vector<uint64_t> mutatedPagesVec;
    mutatedPagesVec.clear();
    const auto markMutatedPage = [&](uint64_t pg) noexcept {
        for (uint64_t existing : mutatedPagesVec) {
            if (existing == pg) return;
        }
        try { mutatedPagesVec.push_back(pg); } catch (...) {}
    };
    const auto isMutatedPage = [&](uint64_t pg) noexcept -> bool {
        for (uint64_t existing : mutatedPagesVec) {
            if (existing == pg) return true;
        }
        return false;
    };

    const auto restageAndInstall = [&](Heap::DirectCbvCacheEntry& e, uint64_t curHash) -> bool {
        D3D12_CONSTANT_BUFFER_VIEW_DESC newDesc{};
        CbvSnapshotPtr newSnapshot;
        if (FAILED(RestageCbv(e.titleAddr, e.titleSize, newDesc, newSnapshot)) || !newSnapshot) {
            return false;
        }
        std::shared_ptr<const NativeView> displacedView;
        bool installed = false;
        {
            auto& stripe = heap.ViewStripe(e.slot);
            std::lock_guard<std::recursive_mutex> viewLock(stripe.mutex);
            const auto it = stripe.views.find(e.slot);
            if (it != stripe.views.end() && it->second && it->second->cbvSnapshot &&
                it->second->cbvTitleAddr == e.titleAddr && it->second->cbvTitleSize == e.titleSize) {
                CpuMirrorToken curTok{};
                const bool hasCbvToken = ReadCpuMirrorSlotToken(heap, e.slot, curTok) &&
                    curTok.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(curTok.kindAndGen) == kCpuMirrorKindCbv;
                if (hasCbvToken) {
                    const bool titleBacked = IsRestageableCbvToken(curTok);
                    const UINT64 tokenAddr = titleBacked ? curTok.cbv.titleAddr : curTok.cbv.gpuVa;
                    const UINT tokenSize = titleBacked ? curTok.cbv.titleSize : curTok.cbv.alignedSize;
                    // A title memcpy can replace the token before the native mirror is scanned.
                    // Let that scan materialize the new source instead of tagging the old CBV with its signature.
                    if (UnpackGen(curTok.kindAndGen) != CbvTokenCheck(curTok) ||
                        tokenAddr != e.titleAddr || tokenSize != e.titleSize) {
                        return false;
                    }
                }
                const D3D12_CPU_DESCRIPTOR_HANDLE dstStaging = heap.CpuAt(e.slot);
                const D3D12_CPU_DESCRIPTOR_HANDLE dstVis{
                    static_cast<SIZE_T>(heap.cpuRanges_[2].At(e.slot))};
                if (dstStaging.ptr != 0u) {
                    device_->CreateConstantBufferView(&newDesc, dstStaging);
                    device_->CopyDescriptorsSimple(
                        1u, dstVis, dstStaging, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                } else {
                    device_->CreateConstantBufferView(&newDesc, dstVis);
                }
                if (heap.HasRawTwinStaging() || heap.HasRawTwinSlot(e.slot)) {
                    WriteRawTwinCbvToHandles(
                        heap, &newDesc, heap.RawTwinStagingCpuAt(e.slot),
                        heap.HasRawTwinSlot(e.slot)
                            ? heap.RawTwinVisibleCpuAt(e.slot)
                            : D3D12_CPU_DESCRIPTOR_HANDLE{});
                }
                displacedView = InstallResolvedSlotViewLocked(
                    heap, e.slot, nullptr, nullptr, false, nullptr, nullptr,
                    newSnapshot, e.titleAddr, e.titleSize, curHash);
                if (hasCbvToken) {
                    heap.StoreLastSyncedTokenSig(e.slot, ComputeCbvStateSig(curTok, newDesc));
                }
                e.prevHash = curHash;
                installed = true;
            }
        }
        if (displacedView && displacedView->cbvSnapshot) {
            heap.RetireCbvSnapshot(displacedView->cbvSnapshot);
        }
        displacedView.reset();
        return installed;
    };

    UINT refreshed = 0u;
    UINT64 aliasHits = 0ull;
    const UINT64 hashedCands = static_cast<UINT64>(heap.cbvUnarmedSlotIndices_.size());
    static thread_local std::vector<uint64_t> activeUnarmedCbvPages;
    activeUnarmedCbvPages.clear();
    uint64_t lastRecordedUnarmedPg = 0ull;
    const auto noteUnarmedCbvPage = [&](uint64_t pg) noexcept {
        if (pg < 0x10000ull || pg == lastRecordedUnarmedPg) return;
        lastRecordedUnarmedPg = pg;
        if (!activeUnarmedCbvPages.empty() && activeUnarmedCbvPages.back() == pg) return;
        try { activeUnarmedCbvPages.push_back(pg); } catch (...) {}
    };
    UINT64 prevTitleAddr = 0ull;
    UINT prevTitleSize = 0u;
    uint64_t prevComputedHash = 0ull;
    for (UINT idx : heap.cbvUnarmedSlotIndices_) {
        auto& e = heap.cbvSlotCache_[idx];
        noteUnarmedCbvPage(e.cpuPage0);
        if (e.singlePage == 0u && e.cpuPage1 != e.cpuPage0) {
            noteUnarmedCbvPage(e.cpuPage1);
        }
        uint64_t curHash = 0ull;
        if (e.titleAddr == prevTitleAddr && e.titleSize == prevTitleSize) {
            curHash = prevComputedHash;
        } else if (!tlsCbvMemo || !tlsCbvMemo->Find(e.titleAddr, e.titleSize, curHash)) {
            if (e.singlePage != 0u && e.cpuAddr >= 0x10000ull) {
                bool skipUnreadable = false;
                if (e.unreadable != 0u) {
                    srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
                    if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(
                            e.titleAddr, /*allow4kLookup=*/true, pgRes) &&
                        pgRes.state == MEM_RESERVE) {
                        skipUnreadable = true;
                    } else {
                        e.unreadable = 0u;
                    }
                }
                if (!skipUnreadable) {
                    curHash = HashCbvCpuBytesDirect(e.titleAddr, e.cpuAddr, e.titleSize);
                    if (curHash == 0ull) {
                        srv_backing::uma_page_cache_detail::PageQueryResult pgRes{};
                        if (srv_backing::uma_page_cache_detail::QueryUmaPageCached(
                                e.titleAddr, /*allow4kLookup=*/true, pgRes) &&
                            pgRes.state == MEM_RESERVE) {
                            e.unreadable = 1u;
                        }
                    } else if (profOn && e.cpuAddr != e.titleAddr) {
                        ++aliasHits;
                    }
                }
            } else {
                bool usedAlias = false;
                curHash = HashCbvTitleBytes(e.titleAddr, e.titleSize, profOn ? &usedAlias : nullptr);
                if (usedAlias) ++aliasHits;
            }
            if (tlsCbvMemo) {
                tlsCbvMemo->Insert(e.titleAddr, e.titleSize, curHash);
            }
            prevTitleAddr = e.titleAddr;
            prevTitleSize = e.titleSize;
            prevComputedHash = curHash;
        } else {
            prevTitleAddr = e.titleAddr;
            prevTitleSize = e.titleSize;
            prevComputedHash = curHash;
        }
        if (curHash == 0ull || curHash == e.prevHash) {
            continue;
        }
        if (e.cpuPage0 >= 0x10000ull) markMutatedPage(e.cpuPage0);
        if (e.singlePage == 0u && e.cpuPage1 >= 0x10000ull) markMutatedPage(e.cpuPage1);
        if (restageAndInstall(e, curHash)) {
            ++refreshed;
        }
    }

    // Arm cold quiet CBV backing pages (iterating ONLY active unarmed pages, never the full
    // armed cbvRoPages_ hash map, and skipping recently-observed backed-off pages in O(1)).
    bool armedPagesAfterRefresh = false;
    if (roEnabled && heap.cbvRoArmedCount_ < heap.cbvRoPages_.size() && !activeUnarmedCbvPages.empty()) {
        static thread_local std::vector<uint64_t> readyPages;
        static thread_local std::vector<uint64_t> newlyArmedPages;
        readyPages.clear();
        newlyArmedPages.clear();
        if (activeUnarmedCbvPages.size() > 1u) {
            std::sort(activeUnarmedCbvPages.begin(), activeUnarmedCbvPages.end());
            activeUnarmedCbvPages.erase(
                std::unique(activeUnarmedCbvPages.begin(), activeUnarmedCbvPages.end()),
                activeUnarmedCbvPages.end());
        }
        const uint64_t cbvArmNowTick = ::GetTickCount64();
        for (uint64_t pageVa : activeUnarmedCbvPages) {
            const auto it = heap.cbvRoPages_.find(pageVa);
            if (it == heap.cbvRoPages_.end()) continue;
            auto& blk = it->second;
            if (blk.armed != 0u) continue;
            if (isMutatedPage(pageVa)) {
                blk.quietStreak = 0u;
                continue;
            }
            if (blk.quietStreak < 255u) {
                ++blk.quietStreak;
            }
            const uint8_t reqQuiet = (blk.faultBackoff == 0u)
                ? uint8_t{2u}
                : static_cast<uint8_t>((std::min<uint32_t>)(
                      32u, 4u << static_cast<uint32_t>((std::min<uint8_t>)(blk.faultBackoff - 1u, 3u))));
            if (blk.unarmable == 0u && blk.quietStreak >= reqQuiet &&
                !tlsCbvBackedOffSkip.IsSkipped(pageVa, cbvArmNowTick)) {
                readyPages.push_back(pageVa);
            }
        }
        if (!readyPages.empty()) {
            static thread_local const uint64_t stackAllocBase = []() noexcept -> uint64_t {
                MEMORY_BASIC_INFORMATION stackMbi{};
                return (VirtualQuery(&stackMbi, &stackMbi, sizeof(stackMbi)) != 0u)
                    ? reinterpret_cast<uint64_t>(stackMbi.AllocationBase)
                    : 0ull;
            }();
            constexpr uint32_t kMaxCbvArmSyscallsPerSubmit = 8u;
            uint32_t armBudget = kMaxCbvArmSyscallsPerSubmit;
            for (uint64_t pageVa : readyPages) {
                if (armBudget == 0u) break;
                const auto it = heap.cbvRoPages_.find(pageVa);
                if (it == heap.cbvRoPages_.end() || it->second.armed != 0u) continue;
                auto& dst = it->second;
                const auto pgState = roGuard.QueryPageState(pageVa);
                if (pgState.faultCooldownActive ||
                    (pgState.backedOff && !pgState.backoffCooldownElapsed)) {
                    if (pgState.backedOff && !pgState.backoffCooldownElapsed) {
                        tlsCbvBackedOffSkip.MarkSkipped(pageVa, cbvArmNowTick + 1000ull);
                    } else if (pgState.faultCooldownActive) {
                        tlsCbvBackedOffSkip.MarkSkipped(pageVa, cbvArmNowTick + 50ull);
                    }
                    continue;
                }
                --armBudget;
                ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof xp{};
                uint64_t armedEp = 0ull;
                ScarlettReadOnlyPageGuard::XmemArmStatus xStatus =
                    ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
                if (roGuard.TryArmXmemMappedPage(pageVa, xp, armedEp, &xStatus)) {
                    dst.primaryPage = xp.primaryPage;
                    dst.peerPage = xp.peerPage;
                    dst.aliasSetHash = xp.aliasSetHash;
                    dst.physicalId = xp.physicalId;
                    dst.sectionMapEpoch = xp.sectionMapEpoch;
                    dst.observedGlobalMapGen = xp.observedGlobalMapGen;
                    dst.roEpoch = armedEp;
                    dst.privateAllocBase = 0ull;
                    dst.pfnSlot = xp.pfnSlot;
                    dst.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                    dst.armed = 1u;
                    dst.ClearSecEpoch();
                    if (dst.faultBackoff > 1u && dst.quietStreak >= 32u) {
                        --dst.faultBackoff;
                    }
                    anyArmStateChanged = true;
                    newlyArmedPages.push_back(pageVa);
                } else if (xStatus == ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
                    const uint64_t privBase =
                        ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(pageVa);
                    // Never arm a thread stack page (e.g. stack-allocated CBVs in host tests).
                    if (privBase != 0ull && privBase != stackAllocBase &&
                        roGuard.TryArmPage(
                            pageVa, 0ull, ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEp)) {
                        dst.primaryPage = pageVa;
                        dst.peerPage = 0ull;
                        dst.aliasSetHash = 0ull;
                        dst.physicalId = 0ull;
                        dst.sectionMapEpoch = 0ull;
                        dst.observedGlobalMapGen = 0ull;
                        dst.roEpoch = armedEp;
                        dst.privateAllocBase = privBase;
                        dst.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                        dst.aliasCount = 1u;
                        dst.armed = 2u;
                        dst.ClearSecEpoch();
                        if (dst.faultBackoff > 1u && dst.quietStreak >= 32u) {
                            --dst.faultBackoff;
                        }
                        anyArmStateChanged = true;
                        newlyArmedPages.push_back(pageVa);
                    } else {
                        dst.unarmable = 1u;
                        dst.quietStreak = 0u;
                    }
                } else if (xStatus == ScarlettReadOnlyPageGuard::XmemArmStatus::CooldownOrBackedOff) {
                    dst.quietStreak = 0u;
                } else {
                    dst.unarmable = 1u;
                    dst.quietStreak = 0u;
                }
            }
            // Post-arm linearizability re-hash: catch any write that landed before VirtualProtect(RO).
            // Only slots in cbvUnarmedSlotIndices_ can reference a newly armed page!
            if (!newlyArmedPages.empty()) {
                armedPagesAfterRefresh = true;
                const auto isNewlyArmedPage = [&](uint64_t pg) noexcept -> bool {
                    if (pg < 0x10000ull) return false;
                    for (uint64_t armedPg : newlyArmedPages) {
                        if (armedPg == pg) return true;
                    }
                    return false;
                };
                for (UINT idx : heap.cbvUnarmedSlotIndices_) {
                    auto& e = heap.cbvSlotCache_[idx];
                    const bool touchesNew =
                        isNewlyArmedPage(e.cpuPage0) ||
                        (e.singlePage == 0u && isNewlyArmedPage(e.cpuPage1));
                    if (!touchesNew) continue;
                    const uint64_t postHash = (e.singlePage != 0u && e.cpuAddr >= 0x10000ull)
                        ? HashCbvCpuBytesDirect(e.titleAddr, e.cpuAddr, e.titleSize)
                        : HashCbvTitleBytes(e.titleAddr, e.titleSize);
                    if (postHash != 0ull && postHash != e.prevHash) {
                        if (restageAndInstall(e, postHash)) {
                            ++refreshed;
                        }
                    }
                }
                for (uint64_t pg : newlyArmedPages) {
                    const auto it = heap.cbvRoPages_.find(pg);
                    if (it == heap.cbvRoPages_.end() || it->second.armed == 0u) continue;
                    auto& blk = it->second;
                    const bool stillClean = (blk.armed == 2u)
                        ? roGuard.IsPrivatePageStillClean(blk.primaryPage, blk.privateAllocBase, blk.roEpoch)
                        : (roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                           (blk.peerPage == 0ull ||
                            roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch)));
                    if (!stillClean) {
                        blk.armed = 0u;
                        blk.quietStreak = 0u;
                        blk.ClearSecEpoch();
                        anyArmStateChanged = true;
                    }
                }
            }
        }
    }

    if (anyArmStateChanged) {
        uint64_t armedCnt = 0ull;
        uint64_t xmemArmedCnt = 0ull;
        uint64_t minPrim = UINT64_MAX, maxPrim = 0ull;
        uint64_t minPeer = UINT64_MAX, maxPeer = 0ull;
        for (const auto& kv : heap.cbvRoPages_) {
            const auto& blk = kv.second;
            if (blk.armed == 0u) continue;
            ++armedCnt;
            if (blk.armed == 1u && blk.physicalId != 0ull) {
                ++xmemArmedCnt;
            }
            if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
            if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
            if (blk.peerPage >= 0x10000ull) {
                if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
            }
        }
        heap.cbvRoArmedCount_ = armedCnt;
        heap.cbvRoXmemArmedCount_ = xmemArmedCnt;
        heap.cbvRoFirstArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? minPrim : 0ull;
        heap.cbvRoLastArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? maxPrim : 0ull;
        heap.cbvRoPeerFirstPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? minPeer : 0ull;
        heap.cbvRoPeerLastPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? maxPeer : 0ull;
    }
    // Descriptor changes and prior guard faults were reflected before the refresh.
    if (armedPagesAfterRefresh) {
        rebuildUnarmedSlotIndices();
    }
    if (roEnabled) {
        const uint64_t nextSeq = (std::max)(preLoopFaultSeq, obsFaultSeq);
        if (nextSeq > heap.cbvRoLastFaultSeq_) {
            heap.cbvRoLastFaultSeq_ = nextSeq;
        }
    }

    if (profOn) {
        if (hashedCands != 0ull) {
            cpuMirrorStats_.xrayMirrorCbvCandidates.fetch_add(hashedCands, std::memory_order_relaxed);
        }
        if (roSkippedSlots != 0ull) {
            cpuMirrorStats_.xrayMirrorCbvRoSkips.fetch_add(roSkippedSlots, std::memory_order_relaxed);
        }
        if (refreshed != 0u) {
            cpuMirrorStats_.xrayDirectCbvRefreshes.fetch_add(refreshed, std::memory_order_relaxed);
            cpuMirrorStats_.xrayMirrorCbvRefreshed.fetch_add(refreshed, std::memory_order_relaxed);
        }
        if (aliasHits != 0ull) {
            cpuMirrorStats_.xrayMirrorCbvAliasHits.fetch_add(aliasHits, std::memory_order_relaxed);
        }
    }
    return refreshed;
}
catch (...)
{
    return 0u;
}

UINT ScarlettDescriptorBridge::DrainBackgroundTextureUpgradesForHeapLocked(
    Heap& heap, bool allowCreate, LONGLONG* outDefDrainTicks) const noexcept
{
    const UINT directSlots = heap.DirectVisibleCount();
    if (directSlots == 0u || !heap.visible_) return 0u;
    const bool hasNoAccess = heap.deferredTexNoAccessCount_.load(std::memory_order_acquire) != 0ull;
    const uint64_t curDefPending = heap.deferredTexPendingCount_.load(std::memory_order_acquire);
    if (!hasNoAccess && (!allowCreate || curDefPending == 0ull)) {
        return 0u;
    }
    const uint64_t curXmemGen = mapped_identity::MappingGeneration();
    const uint64_t curXcrdEpoch = srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
    uint64_t curStreamRetryEpoch = SplitMix64(
        curXmemGen ^ SplitMix64(curXcrdEpoch + 0xBF58476D1CE4E5B9ull));
    if (curStreamRetryEpoch == 0ull) curStreamRetryEpoch = 1ull;
    if (hasNoAccess) {
        static const LONGLONG kNoAccessPromoteBudgetTicks = QpcTicksForTenthMs(5LL);     // 0.5 ms
        static const LONGLONG kNoAccessPromoteFallbackTicks = QpcTicksForTenthMs(2500LL); // 250.0 ms
        const bool streamChanged =
            heap.lastNoAccessRetryEpoch_.load(std::memory_order_acquire) != curStreamRetryEpoch;
        const LONGLONG prevNoAccessQpc = heap.lastNoAccessRetryQpc_.load(std::memory_order_relaxed);
        const LONGLONG noAccessNowQpc = streamChanged ? 0LL : QpcNow();
        const bool fallbackDue = !streamChanged &&
            (prevNoAccessQpc == 0LL || (noAccessNowQpc - prevNoAccessQpc) >= kNoAccessPromoteFallbackTicks);
        if (streamChanged || fallbackDue) {
            bool promoteCompleted = false;
            const UINT promoted = PromoteReadableNoAccessDeferredTexLocked(
                heap, 512u, kNoAccessPromoteBudgetTicks, &promoteCompleted);
            if (promoted > 0u) {
                heap.lastEmptyDefDrainEpoch_.store(0ull, std::memory_order_release);
                heap.lastEmptyDefDrainQpc_.store(0LL, std::memory_order_release);
            }
            if (promoteCompleted) {
                heap.lastNoAccessRetryEpoch_.store(curStreamRetryEpoch, std::memory_order_release);
                heap.lastNoAccessRetryQpc_.store(QpcNow(), std::memory_order_relaxed);
            }
        }
    }
    const uint64_t pendingAfterPromote = heap.deferredTexPendingCount_.load(std::memory_order_acquire);
    if (!allowCreate || pendingAfterPromote == 0ull) {
        return 0u;
    }
    static const LONGLONG kBindlessDeferredDrainTicksLow = QpcTicksForTenthMs(15LL);    // 1.5 ms
    static const LONGLONG kBindlessDeferredDrainTicksBoost = QpcTicksForTenthMs(25LL);  // 2.5 ms (<1500 MB srvTex & >=750 MB local headroom)
    static const LONGLONG kBindlessDeferredDrainTicksBurst = QpcTicksForTenthMs(50LL);  // 5.0 ms (scene-cut burst: pending >= 64 & local < 75%)
    static const LONGLONG kDefDrainMinDryBackoffLow = QpcTicksForTenthMs(500LL);        // 50.0 ms
    static const LONGLONG kDefDrainMinDryBackoffBoost = QpcTicksForTenthMs(250LL);      // 25.0 ms (<1500 MB srvTex & >=750 MB local headroom)
    static const LONGLONG kDefDrainMinDryBackoffBurst = QpcTicksForTenthMs(100LL);      // 10.0 ms (scene-cut burst)
    static const LONGLONG kDefDrainDryBackoffTicks = QpcTicksForTenthMs(2500LL);        // 250.0 ms
    constexpr UINT64 kDefDrainBoostSrvTexCeilingBytes = 1500ull * 1024ull * 1024ull;
    constexpr uint64_t kDefDrainSceneBurstMinPending = 64ull;
    bool allowBoost = false;
    bool allowSceneBurst = false;
    if (const auto account = PhysicalMemoryAccount::GetPrimaryAccount()) {
        constexpr UINT64 kDefDrainSceneBurstSrvTexCeilingBytes = 1650ull * 1024ull * 1024ull;
        allowBoost = (account->LiveSrvTextureBytes() < kDefDrainBoostSrvTexCeilingBytes);
        allowSceneBurst =
            (account->LiveSrvTextureBytes() < kDefDrainSceneBurstSrvTexCeilingBytes) &&
            (pendingAfterPromote >= kDefDrainSceneBurstMinPending);
    }
    const UINT drainMaxCreates = allowSceneBurst ? 512u : (allowBoost ? 256u : 128u);
    const LONGLONG drainBudgetTicks = allowSceneBurst
        ? kBindlessDeferredDrainTicksBurst
        : (allowBoost ? kBindlessDeferredDrainTicksBoost : kBindlessDeferredDrainTicksLow);
    const LONGLONG minDryBackoffTicks = allowSceneBurst
        ? kDefDrainMinDryBackoffBurst
        : (allowBoost ? kDefDrainMinDryBackoffBoost : kDefDrainMinDryBackoffLow);
    const uint64_t curEvictEpoch = deferredTexEvictEpoch_.load(std::memory_order_acquire);
    const uint64_t curDefEpoch = SplitMix64(curStreamRetryEpoch ^ curEvictEpoch);
    const LONGLONG defDrainProfT0 = QpcNow();
    const LONGLONG prevDryQpc = heap.lastEmptyDefDrainQpc_.load(std::memory_order_acquire);
    const uint64_t prevDryCount = heap.lastEmptyDefDrainCount_.load(std::memory_order_acquire);
    const bool noNewPendingAndNoEvict =
        (prevDryQpc != 0LL &&
         pendingAfterPromote <= prevDryCount &&
         curEvictEpoch == heap.lastEmptyDefDrainEvictEpoch_.load(std::memory_order_acquire));
    const bool minDrySkip =
        noNewPendingAndNoEvict &&
        (defDrainProfT0 - prevDryQpc) < minDryBackoffTicks;
    const bool fullDrySkip =
        noNewPendingAndNoEvict &&
        curDefEpoch != 0ull &&
        curDefEpoch == heap.lastEmptyDefDrainEpoch_.load(std::memory_order_acquire) &&
        (defDrainProfT0 - prevDryQpc) < kDefDrainDryBackoffTicks;
    if (minDrySkip || fullDrySkip) {
        return 0u;
    }
    UINT defSynced = 0u;
    const UINT defCreated = DrainDeferredTexPendingLocked(
        heap, drainMaxCreates, drainBudgetTicks, &defSynced);
    if (defCreated == 0u && defSynced == 0u) {
        heap.lastEmptyDefDrainEpoch_.store(curDefEpoch, std::memory_order_release);
        heap.lastEmptyDefDrainEvictEpoch_.store(curEvictEpoch, std::memory_order_release);
        heap.lastEmptyDefDrainCount_.store(pendingAfterPromote, std::memory_order_release);
        heap.lastEmptyDefDrainQpc_.store(QpcNow(), std::memory_order_release);
    } else {
        heap.lastEmptyDefDrainEpoch_.store(0ull, std::memory_order_release);
        heap.lastEmptyDefDrainEvictEpoch_.store(0ull, std::memory_order_release);
        heap.lastEmptyDefDrainCount_.store(0ull, std::memory_order_release);
        heap.lastEmptyDefDrainQpc_.store(0LL, std::memory_order_release);
        if (heap.visibleWorkEpochs_) {
            heap.visibleWorkEpochs_->materializedGen_.fetch_add(1ull, std::memory_order_release);
        }
    }
    if (outDefDrainTicks) *outDefDrainTicks += (QpcNow() - defDrainProfT0);
    return defSynced;
}

UINT ScarlettDescriptorBridge::DrainBackgroundTextureUpgradesLocked(
    bool allowCreate, LONGLONG* outDefDrainTicks) const noexcept
{
    const bool hasNoAccess = HasAnyShaderVisibleDeferredTexNoAccess();
    const bool hasPending = allowCreate && HasAnyShaderVisibleDeferredTexPending();
    if (!hasNoAccess && !hasPending) {
        return 0u;
    }
    cpuMirrorStats_.bgTexUpgradeDrains.fetch_add(1ull, std::memory_order_relaxed);
    UINT totalSynced = 0u;
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (Heap* heap : viewHeaps) {
        if (!heap || !heap->visible_) continue;
        totalSynced += DrainBackgroundTextureUpgradesForHeapLocked(*heap, allowCreate, outDefDrainTicks);
    }
    return totalSynced;
}

UINT ScarlettDescriptorBridge::SyncTouchedMirroredHeapsForSubmission(
    const MirroredHeapSubmissionSyncOptions& options) const noexcept
{
    if (!cpuCopyMirrorEnabled_.load(std::memory_order_acquire)) return 0u;
    const QueryWriteWatchFn queryFn = options.queryWriteWatch;
    const HasWriteWatchFn hasFn = options.hasWriteWatch;
    const bool allowDeferredUmaTex = options.allowDeferredUmaTex;
    const bool filterByTouched = !options.touchedVisibleHeaps.empty();
    const bool skipAllHeapScans = !filterByTouched && !options.syncAllWhenEmpty;
    const auto isHeapTouched = [&](const Heap* heap) noexcept -> bool {
        if (!filterByTouched) return true;
        ID3D12DescriptorHeap* const native = heap->visible_.Get();
        for (ID3D12DescriptorHeap* touched : options.touchedVisibleHeaps) {
            if (touched == native) return true;
        }
        return false;
    };
    UINT totalSynced = 0u;
    UINT64 activeWatchHeaps = 0ull;
    const bool mirrorProfOn = PhaseProfileRuntimeEnabled();
    LONGLONG mirrorCbvTicksLocal = 0LL;
    LONGLONG mirrorRebindTicksLocal = 0LL;
    LONGLONG mirrorPendTicksLocal = 0LL;
    LONGLONG mirrorDefDrainTicksLocal = 0LL;
    LONGLONG mirrorScanTicksLocal = 0LL;
    LONGLONG mirrorSampTicksLocal = 0LL;
    UINT64 mirrorRoBlocksSkippedLocal = 0ull;
    UINT64 mirrorRoBlocksVisitedLocal = 0ull;
    BridgeSharedLockGuard lock(*this);
    const auto& viewHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)];
    for (Heap* heap : viewHeaps) {
        if (skipAllHeapScans) break;
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) continue;
        if (!isHeapTouched(heap)) {
            cpuMirrorStats_.touchedHeapSyncSkips.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        const LONGLONG cbvT0 = mirrorProfOn ? QpcNow() : 0LL;
        totalSynced += RefreshDirectTitleCbvsLocked(*heap);
        if (mirrorProfOn) mirrorCbvTicksLocal += (QpcNow() - cbvT0);
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        const UINT64 baseAddr = heap->cpuRanges_[0].base;
        if (directSlots == 0u || slotStride < sizeof(CpuMirrorToken) || baseAddr == 0ull) continue;
        const UINT64 directBytes64 = UINT64{directSlots} * slotStride;
        if (directBytes64 > (std::numeric_limits<SIZE_T>::max)()) continue;
        const SIZE_T directBytes = static_cast<SIZE_T>(directBytes64);
        const auto isDeferredTexPending = [&](UINT slot) noexcept -> bool {
            const UINT w = slot >> 6u;
            return heap->deferredTexPendingBits_ != nullptr && w < heap->deferredTexPendingWordCount_ &&
                (heap->deferredTexPendingBits_[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) != 0ull;
        };
        const auto isPublishedDeferredPlaceholder = [&](UINT slot, uint64_t sig, uint64_t published) noexcept {
            return sig != 0ull && published == ComputeDeferredPlaceholderTokenSig(sig) && isDeferredTexPending(slot);
        };
        const auto requeueDeferredIfSkipped =
            [&](UINT slot, const CpuMirrorToken& tok, uint64_t sig, bool usedAllowDeferredTex) noexcept {
            auto* const curSigs = heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
            const uint64_t afterSig = (curSigs && slot < heap->lastSyncedTokenSigCount_)
                ? curSigs[slot].load(std::memory_order_acquire) : 0ull;
            if (isPublishedDeferredPlaceholder(slot, sig, afterSig)) return true;
            if (usedAllowDeferredTex || sig == 0ull) return false;
            if (!IsTokenSigMatched(tok, sig, afterSig) && afterSig != ComputeFailedTokenSig(sig) &&
                afterSig != ComputeEvictedTokenSig(sig)) {
                return heap->EnqueueVaRebindDirtySlot(slot);
            }
            return true;
        };
        // Unified per-heap Descriptor Work Journal drain (pending-raw, deduped VA rebinds,
        // dirty staging flushes, and materialized lazy upgrades).
        totalSynced += DrainHeapDirectWorkLocked(
            *heap, allowDeferredUmaTex, /*isSubmission=*/true,
            mirrorProfOn ? &mirrorRebindTicksLocal : nullptr,
            mirrorProfOn ? &mirrorPendTicksLocal : nullptr);
        // Bounded revival of direct-bindless buffer SRV/UAV slots detached from the
        // dynamic ring. Sparse geometry has no rotating static-slab capacity limit.
        // Back off while dynamic slabs detach to avoid repeated re-upload churn.
        if (HasAnyEvictedDirectBufSlotHint() && directSlots > 0u) {
            constexpr uint64_t kMaxReviveDetachedSlabs = 8ull;
            constexpr uint64_t kDynDetachCooldownThreshold = 2ull;
            const auto slabStats = srv_backing::SnapshotUmaBufferSlabPoolStats();
            const uint64_t nowTickMs = static_cast<uint64_t>(::GetTickCount64());
            uint64_t prevDynDet = evictedDirectBufReviveLastDynDet_.load(std::memory_order_relaxed);
            if (slabStats.totalDynDetached > prevDynDet) {
                if (evictedDirectBufReviveLastDynDet_.compare_exchange_strong(
                        prevDynDet, slabStats.totalDynDetached, std::memory_order_acq_rel)) {
                    if (slabStats.detachedSlabs > kDynDetachCooldownThreshold) {
                        evictedDirectBufReviveCooldownUntilMs_.store(
                            nowTickMs + 500ull, std::memory_order_release);
                    }
                }
            }
            const uint64_t cooldownUntilMs =
                evictedDirectBufReviveCooldownUntilMs_.load(std::memory_order_acquire);
            bool allowDirectBufRevival =
                (slabStats.detachedSlabs <= kMaxReviveDetachedSlabs) &&
                (nowTickMs >= cooldownUntilMs);

            if (allowDirectBufRevival) {
                const LONGLONG reviveProfT0 = mirrorProfOn ? QpcNow() : 0LL;
                static const LONGLONG kEvictedBufReviveBudgetTicks = QpcTicksForTenthMs(10LL); // 1.0 ms
                const LONGLONG reviveStartQpc = QpcNow();
                constexpr UINT maxRevivals = 64u;
                std::atomic<uint64_t>* const curSigs =
                    heap->lastSyncedTokenSigPtr_.load(std::memory_order_acquire);
                const UINT sigCount = curSigs ? heap->lastSyncedTokenSigCount_ : 0u;
                const UINT scanLimit = (std::min)(directSlots, kEvictedDirectBufHintSlots);
                if (curSigs && sigCount > 0u && scanLimit > 0u) {
                    const UINT maxWords = (scanLimit + 63u) >> 6u;
                    const UINT maxL0Words = (maxWords + 63u) >> 6u;
                    UINT maxOtherDirectSlots = 0u;
                    for (const Heap* h : viewHeaps) {
                        if (h && h != heap && h->visible_ && h->mirrorXboxCpu_) {
                            maxOtherDirectSlots = (std::max)(maxOtherDirectSlots, h->DirectVisibleCount());
                        }
                    }
                    const UINT startL0 =
                        (evictedDirectBufReviveCursor_.load(std::memory_order_relaxed) >> 12u) % maxL0Words;
                    UINT revivedCount = 0u;
                    UINT nextCursorSlot = 0u;
                    bool hitBudget = false;
                    for (UINT l0Step = 0u; l0Step < maxL0Words && !hitBudget; ++l0Step) {
                        const UINT l0 = (startL0 + l0Step) % maxL0Words;
                        uint64_t l0Bits = evictedDirectBufHintL0Bits_[l0].load(std::memory_order_acquire);
                        while (l0Bits != 0ull && !hitBudget) {
                            const UINT l0BitIdx = static_cast<UINT>(std::countr_zero(l0Bits));
                            l0Bits &= l0Bits - 1ull;
                            const UINT wordIdx = (l0 << 6u) + l0BitIdx;
                            if (wordIdx >= maxWords) continue;
                            uint64_t wordBits = evictedDirectBufHintBits_[wordIdx].load(std::memory_order_acquire);
                            if (wordBits == 0ull) {
                                const uint64_t l0Mask = uint64_t{1} << l0BitIdx;
                                evictedDirectBufHintL0Bits_[l0].fetch_and(~l0Mask, std::memory_order_seq_cst);
                                if (evictedDirectBufHintBits_[wordIdx].load(std::memory_order_seq_cst) != 0ull) {
                                    evictedDirectBufHintL0Bits_[l0].fetch_or(l0Mask, std::memory_order_seq_cst);
                                }
                                continue;
                            }
                            bool clearedAnyInWord = false;
                            while (wordBits != 0ull && !hitBudget) {
                                const UINT bitIdx = static_cast<UINT>(std::countr_zero(wordBits));
                                wordBits &= wordBits - 1ull;
                                const UINT slot = (wordIdx << 6u) + bitIdx;
                                if (slot >= scanLimit || slot >= sigCount) continue;
                                const bool canClearSlotHint = (slot >= maxOtherDirectSlots);
                                CpuMirrorToken tok{};
                                const void* srcPtr = reinterpret_cast<const void*>(
                                    static_cast<SIZE_T>(heap->cpuRanges_[0].At(slot)));
                                const bool readOk = heap->mirrorRangeValidated_
                                    ? (std::memcpy(&tok, srcPtr, sizeof(CpuMirrorToken)), true)
                                    : descriptor_bridge_detail::SehCopyMemory(&tok, srcPtr, sizeof(CpuMirrorToken));
                                if (!readOk) continue;
                                const uint64_t sig = (tok.magic == kCpuMirrorTokenMagic)
                                    ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                                const uint64_t evictedSig = (sig != 0ull) ? ComputeEvictedTokenSig(sig) : 0ull;
                                const uint64_t curSig = curSigs[slot].load(std::memory_order_acquire);
                                if (evictedSig == 0ull || curSig != evictedSig) {
                                    if (canClearSlotHint) {
                                        ClearEvictedDirectBufSlotHint(slot);
                                        clearedAnyInWord = true;
                                    }
                                    continue;
                                }
                                const bool ok = SyncDirectMirroredSlot(
                                    *heap, slot, tok, sig, /*pendingSeq=*/0ull, /*rematerializeIfUninit=*/true,
                                    /*allowDeferredTexCreate=*/false);
                                if (ok) {
                                    ++totalSynced;
                                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                                }
                                const uint64_t afterSig = curSigs[slot].load(std::memory_order_acquire);
                                if (canClearSlotHint && (ok || afterSig != evictedSig || !IsPendingRawToken(tok))) {
                                    ClearEvictedDirectBufSlotHint(slot);
                                    clearedAnyInWord = true;
                                }
                                ++revivedCount;
                                nextCursorSlot = (slot + 1u) % scanLimit;
                                if (revivedCount >= maxRevivals ||
                                    ((revivedCount & 7u) == 0u &&
                                     (QpcNow() - reviveStartQpc) >= kEvictedBufReviveBudgetTicks)) {
                                    hitBudget = true;
                                }
                            }
                            if (clearedAnyInWord &&
                                evictedDirectBufHintBits_[wordIdx].load(std::memory_order_seq_cst) == 0ull) {
                                const uint64_t l0Mask = uint64_t{1} << l0BitIdx;
                                evictedDirectBufHintL0Bits_[l0].fetch_and(~l0Mask, std::memory_order_seq_cst);
                                if (evictedDirectBufHintBits_[wordIdx].load(std::memory_order_seq_cst) != 0ull) {
                                    evictedDirectBufHintL0Bits_[l0].fetch_or(l0Mask, std::memory_order_seq_cst);
                                }
                            }
                        }
                    }
                    if (hitBudget) {
                        evictedDirectBufReviveCursor_.store(nextCursorSlot, std::memory_order_relaxed);
                    }
                }
                if (mirrorProfOn) mirrorRebindTicksLocal += (QpcNow() - reviveProfT0);
            }
        }
        const uint64_t curTopoEpoch = vaTopologyEpoch_.load(std::memory_order_acquire);
        const uint64_t curXmemGen = mapped_identity::MappingGeneration();
        const uint64_t curXcrdEpoch = srv_backing::XcrdapiDirtyRangeTracker::Instance().CurrentEpoch();
        uint64_t curStreamRetryEpoch = SplitMix64(
            curXmemGen ^ SplitMix64(curXcrdEpoch + 0xBF58476D1CE4E5B9ull));
        if (curStreamRetryEpoch == 0ull) curStreamRetryEpoch = 1ull;
        const LONGLONG scanProfT0 = mirrorProfOn ? QpcNow() : 0LL;
        // Retry transient ComputeFailedTokenSig slots immediately on full registry clear
        // (vaGlobalClearEpoch_), and at most once per 250 ms on registry topology or
        // XMem/XCRDAPI streaming advances. VA-exact resource creations already wake
        // affected slots immediately via deferredVaShards_ + EnqueueVaRebindDirtySlot.
        static const LONGLONG kStreamFailedRetryIntervalTicks = QpcTicksForTenthMs(2500LL); // 250.0 ms
        static const LONGLONG kTopoFailedRetryIntervalTicks = QpcTicksForTenthMs(2500LL);   // 250.0 ms
        const uint64_t curGlobalClearForRetry = vaGlobalClearEpoch_.load(std::memory_order_acquire);
        bool topoRetryDue = false;
        LONGLONG retryCheckQpc = 0LL;
        if (heap->lastFailedRetryGlobalClearEpoch_.load(std::memory_order_acquire) != curGlobalClearForRetry) {
            topoRetryDue = true;
        } else if (heap->lastFailedRetryEpoch_.load(std::memory_order_acquire) != curTopoEpoch) {
            const LONGLONG prevTopoQpc = heap->lastTopoFailedRetryQpc_.load(std::memory_order_relaxed);
            retryCheckQpc = QpcNow();
            topoRetryDue = (prevTopoQpc == 0LL ||
                            (retryCheckQpc - prevTopoQpc) >= kTopoFailedRetryIntervalTicks);
        }
        bool streamRetryDue = false;
        if (heap->lastStreamFailedRetryEpoch_.load(std::memory_order_acquire) != curStreamRetryEpoch) {
            const LONGLONG prevStreamQpc = heap->lastStreamFailedRetryQpc_.load(std::memory_order_relaxed);
            if (retryCheckQpc == 0LL) retryCheckQpc = QpcNow();
            streamRetryDue = (prevStreamQpc == 0LL ||
                              (retryCheckQpc - prevStreamQpc) >= kStreamFailedRetryIntervalTicks);
        }
        const bool retryFailedSlots = topoRetryDue || streamRetryDue;
        const bool useWatch = hasFn != nullptr && queryFn != nullptr &&
            hasFn(reinterpret_cast<LPCVOID>(static_cast<SIZE_T>(baseAddr)), directBytes) != FALSE;
        if (useWatch || heap->mirrorWatchNeedsRescan_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> watchLock(heap->mirrorWatchMutex_);
            if (useWatch) ++activeWatchHeaps;
            static const LONGLONG kBindlessWatchTexBudgetTicks = QpcTicksForTenthMs(20LL);    // 2.0 ms
            static const LONGLONG kBindlessFailedRetryBudgetTicks = QpcTicksForTenthMs(5LL);  // 0.5 ms
            static const LONGLONG kBindlessFailedRetryThrottleTicks = QpcTicksForTenthMs(80LL); // 8.0 ms
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::array<CpuMirrorToken, 256u> watchChunk{};
            const LONGLONG watchStartQpc = QpcNow();
            bool watchTexBudgetHit = !allowDeferredUmaTex;
            UINT watchSyncCalls = 0u;
            const auto syncWatchSlots = [&](UINT firstSlot, UINT endSlot) noexcept {
                bool complete = true;
                for (UINT chunkStart = firstSlot; chunkStart < endSlot;
                     chunkStart += static_cast<UINT>(watchChunk.size())) {
                    const UINT chunkLen = (std::min)(
                        static_cast<UINT>(watchChunk.size()), endSlot - chunkStart);
                    const auto* source = reinterpret_cast<const uint8_t*>(
                        static_cast<uintptr_t>(heap->cpuRanges_[0].At(chunkStart)));
                    // [base, end) was validated at heap creation, which does
                    // not pin title-supplied memory against later remaps.
                    const bool chunkRead = slotStride == sizeof(CpuMirrorToken) &&
                        descriptor_bridge_detail::SehCopyMemory(
                            watchChunk.data(), source, SIZE_T{chunkLen} * sizeof(CpuMirrorToken));
                    for (UINT ci = 0u; ci < chunkLen; ++ci) {
                        const UINT slot = chunkStart + ci;
                        CpuMirrorToken tok{};
                        if (chunkRead) {
                            tok = watchChunk[ci];
                        } else if (!descriptor_bridge_detail::SehCopyMemory(
                                       &tok, source + SIZE_T{ci} * slotStride, sizeof(tok))) {
                            complete = false;
                            continue;
                        }
                        const uint64_t sig = (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                        const auto tokenHandled = [&](uint64_t published) noexcept {
                            return IsTokenSigMatched(tok, sig, published) ||
                                (sig != 0ull && (published == ComputeEvictedTokenSig(sig) ||
                                                 published == ComputeFailedTokenSig(sig))) ||
                                isPublishedDeferredPlaceholder(slot, sig, published);
                        };
                        const bool hasSig = sigs && slot < sigCount;
                        if (tokenHandled(hasSig ? sigs[slot].load(std::memory_order_acquire) : 0ull)) continue;
                        const bool allowTexCreate = allowDeferredUmaTex && !watchTexBudgetHit;
                        if (SyncDirectMirroredSlot(*heap, slot, tok, sig, 0ull, false, allowTexCreate)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                        } else {
                            const bool queued = (sig != 0ull) &&
                                requeueDeferredIfSkipped(slot, tok, sig, allowTexCreate);
                            const uint64_t publishedAfter = hasSig
                                ? sigs[slot].load(std::memory_order_acquire) : 0ull;
                            if (!queued && !tokenHandled(publishedAfter) &&
                                !heap->EnqueueVaRebindDirtySlot(slot)) {
                                complete = false;
                            }
                        }
                        if (!watchTexBudgetHit && (++watchSyncCalls & 15u) == 0u &&
                            (QpcNow() - watchStartQpc) >= kBindlessWatchTexBudgetTicks) {
                            watchTexBudgetHit = true;
                        }
                    }
                }
                return complete;
            };
            bool complete = useWatch && !heap->mirrorWatchNeedsRescan_.load(std::memory_order_relaxed) &&
                VisitResetDescriptorPages(queryFn, static_cast<uintptr_t>(baseAddr), directBytes, slotStride, directSlots,
                    [&](UINT begin, UINT end) {
                        cpuMirrorStats_.bindlessPages.fetch_add(1ull, std::memory_order_relaxed);
                        return syncWatchSlots(begin, end);
                    });
            if (!complete) {
                // Dirty bits may already have been reset. Re-read the complete
                // heap rather than retrying the query for those same bits.
                complete = syncWatchSlots(0u, directSlots);
            }
            heap->mirrorWatchNeedsRescan_.store(!complete, std::memory_order_release);
            if (complete && retryFailedSlots) {
                const LONGLONG retryStartQpc = QpcNow();
                bool throttledRetry = false;
                if (directSlots > 16384u) {
                    const LONGLONG prevRetryQpc = heap->lastBindlessRollingScanQpc_.load(std::memory_order_relaxed);
                    throttledRetry = (prevRetryQpc != 0LL && (retryStartQpc - prevRetryQpc) < kBindlessFailedRetryThrottleTicks);
                }
                if (!throttledRetry) {
                    bool skippedDeferredRetry = false, retryBudgetHit = false;
                    UINT nextRetrySlot = 0u, retryChecked = 0u, retryAttempted = 0u;
                    const UINT retryLimit = (std::min)(directSlots, sigCount);
                    if (sigs != nullptr && retryLimit > 0u) {
                        auto* const nzBits = heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
                        const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
                        const UINT startSlot = heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % retryLimit;
                        const auto checkRetryBudget = [&](UINT resumeSlot) noexcept -> bool {
                            if ((QpcNow() - retryStartQpc) >= kBindlessFailedRetryBudgetTicks) {
                                retryBudgetHit = true;
                                nextRetrySlot = resumeSlot % retryLimit;
                                return true;
                            }
                            return false;
                        };
                        const auto retryOneSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                            const uint64_t prevSig = sigs[slot].load(std::memory_order_relaxed);
                            if (prevSig == 0ull) return true;
                            CpuMirrorToken tok{};
                            if (preReadTok) tok = *preReadTok;
                            else if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) return true;
                            if (tok.magic != kCpuMirrorTokenMagic) return true;
                            const uint64_t sig = ComputeCpuMirrorTokenSig(tok);
                            if (sig == 0ull || prevSig != ComputeFailedTokenSig(sig)) return true;
                            const bool allowTexCreate = allowDeferredUmaTex && !watchTexBudgetHit;
                            if (SyncDirectMirroredSlot(*heap, slot, tok, sig, 0ull, false, allowTexCreate)) {
                                ++totalSynced;
                                cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            } else if (!allowTexCreate && sigs[slot].load(std::memory_order_acquire) == prevSig) {
                                skippedDeferredRetry = true;
                            }
                            return ((++retryAttempted & 3u) != 0u) || !checkRetryBudget(slot + 1u);
                        };
                        if (nzBits != nullptr && nzWords > 0u) {
                            const auto retryWordRange = [&](UINT firstWord, UINT endWord) noexcept -> bool {
                                std::array<CpuMirrorToken, 64u> wordTokens{};
                                for (UINT w = firstWord; w < endWord; ++w) {
                                    uint64_t bits = nzBits[w].load(std::memory_order_acquire);
                                    if (!bits) continue;
                                    const UINT wordBase = w << 6u;
                                    const UINT wordSlots = (std::min)(64u, retryLimit - wordBase);
                                    const bool readWholeWord = (std::popcount(bits) > 1) &&
                                        ReadCpuMirrorTokenRange(*heap, wordBase, wordSlots, wordTokens.data());
                                    while (bits != 0ull) {
                                        const UINT bitIdx = static_cast<UINT>(std::countr_zero(bits));
                                        bits &= bits - 1ull;
                                        const UINT slot = wordBase + bitIdx;
                                        if (slot >= retryLimit) break;
                                        if ((++retryChecked & 31u) == 0u && checkRetryBudget(slot)) return false;
                                        if (!retryOneSlot(slot, readWholeWord ? &wordTokens[bitIdx] : nullptr)) return false;
                                    }
                                }
                                return true;
                            };
                            const UINT maxWord = (std::min)(((retryLimit - 1u) >> 6u) + 1u, nzWords);
                            const UINT startWord = (startSlot >> 6u) % maxWord;
                            if (retryWordRange(startWord, maxWord) && startWord > 0u) (void)retryWordRange(0u, startWord);
                        } else {
                            auto retryLinear = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                                for (UINT slot = rangeBegin; slot < rangeEnd; ++slot) {
                                    if ((++retryChecked & 63u) == 0u && checkRetryBudget(slot)) return false;
                                    if (!retryOneSlot(slot, nullptr)) return false;
                                }
                                return true;
                            };
                            if (retryLinear(startSlot, retryLimit) && startSlot > 0u) (void)retryLinear(0u, startSlot);
                        }
                    }
                    if (retryBudgetHit) {
                        heap->bindlessSyncCursor_.store(nextRetrySlot, std::memory_order_relaxed);
                        if (directSlots > 16384u) {
                            heap->lastBindlessRollingScanQpc_.store(QpcNow(), std::memory_order_relaxed);
                        }
                    } else {
                        heap->bindlessSyncCursor_.store(0u, std::memory_order_relaxed);
                        heap->lastBindlessRollingScanQpc_.store(0LL, std::memory_order_relaxed);
                        if (!skippedDeferredRetry) {
                            const LONGLONG retryDoneQpc = (topoRetryDue || streamRetryDue) ? QpcNow() : 0LL;
                            if (topoRetryDue) {
                                heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                                heap->lastFailedRetryGlobalClearEpoch_.store(curGlobalClearForRetry, std::memory_order_release);
                                heap->lastTopoFailedRetryQpc_.store(retryDoneQpc, std::memory_order_relaxed);
                            }
                            if (streamRetryDue) {
                                heap->lastStreamFailedRetryEpoch_.store(curStreamRetryEpoch, std::memory_order_release);
                                heap->lastStreamFailedRetryQpc_.store(retryDoneQpc, std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        } else {
            const UINT scanSlots = directSlots;
            // Always scan 100% of direct-visible slots on every submission so raw-memcpy'd
            // culling/mesh/buffer/UAV/CBV descriptors are mirrored before GPU execution.
            // Only deferred UMA texture creation stays time- and count-budgeted.
            static const LONGLONG kBindlessQpcBudgetTicks = QpcTicksForTenthMs(35LL); // 3.5 ms for deferred tex creates
            std::atomic<uint64_t>* const sigs = heap->EnsureLastSyncedTokenSigs();
            const UINT sigCount = sigs ? heap->lastSyncedTokenSigCount_ : 0u;
            std::atomic<uint64_t>* const nzBits = heap->lastSyncedTokenNonZeroBitsPtr_.load(std::memory_order_acquire);
            const UINT nzWords = nzBits ? heap->lastSyncedTokenNonZeroWords_ : 0u;
            const uint8_t* const basePtr = reinterpret_cast<const uint8_t*>(static_cast<SIZE_T>(baseAddr));
            const bool validated = heap->mirrorRangeValidated_;
            LONGLONG syncStartQpc = 0LL;
            bool hasStartQpc = false;
            constexpr UINT kMaxBindlessDeferredPerFrame = 512u;
            constexpr UINT kMaxColdEvictedRevivalsPerScan = 8u;
            UINT deferredSyncedThisFrame = 0u, coldRevivedThisScan = 0u;
            bool allowColdEvictRevival = allowDeferredUmaTex;
            bool deferredBudgetHit = !allowDeferredUmaTex, hasDeferredNextCursor = false;
            UINT nextCursor = 0u;
            const UINT startCursor = allowDeferredUmaTex
                ? (heap->bindlessSyncCursor_.load(std::memory_order_relaxed) % scanSlots)
                : 0u;
            const bool rollingPageHashEligible = validated && slotStride == sizeof(CpuMirrorToken);
            const UINT rollingPageCount = rollingPageHashEligible ? ((scanSlots + 127u) >> 7u) : 0u;
            std::atomic<uint64_t>* rollingHashes = nullptr;
            if (rollingPageCount > 0u) {
                rollingHashes = heap->rollingPageHashesPtr_.load(std::memory_order_acquire);
                if (!rollingHashes) {
                    std::lock_guard<std::mutex> sigLock(heap->lastSyncedSigMutex_);
                    rollingHashes = heap->rollingPageHashesPtr_.load(std::memory_order_acquire);
                    if (!rollingHashes) {
                        std::unique_ptr<std::atomic<uint64_t>[]> created(
                            new (std::nothrow) std::atomic<uint64_t>[size_t{rollingPageCount} * 2u]{});
                        if (created) {
                            rollingHashes = created.get();
                            heap->rollingPageHashCount_ = rollingPageCount;
                            heap->rollingPageHashes_ = std::move(created);
                            heap->rollingPageHashesPtr_.store(rollingHashes, std::memory_order_release);
                        }
                    }
                } else if (heap->rollingPageHashCount_ < rollingPageCount) {
                    rollingHashes = nullptr;
                }
            }
            // Only global clear epochs that invalidate slots without clearing individual
            // lastSyncedTokenSig_ / rollingPageHashes_ belong in the rolling salt
            // (PurgeNativeViewResource and NotifyTitleVaResourceCreated already update
            // affected slot sigs / rolling pages and enqueue vaRebindDirtySlots_).
            const uint64_t curGlobalClearEpoch = vaGlobalClearEpoch_.load(std::memory_order_acquire);
            const uint64_t rollingEpochSalt = SplitMix64(
                curGlobalClearEpoch ^ 0xA0761D6478BD642Full);
            UINT64 mirrorPagesScannedLocal = 0ull, mirrorPagesSkippedLocal = 0ull;
            bool curPageClean = true;
            bool curPageHasFailed = false;
            bool curPageHasDeferredPend = false;
#if defined(_M_X64) || defined(__x86_64__)
            static const bool s_mirrorHasAvx2 = []() noexcept -> bool {
                int cpuInfo[4]{};
                __cpuid(cpuInfo, 0);
                if (cpuInfo[0] < 7) return false;
                __cpuid(cpuInfo, 1);
                const bool osxsave = (cpuInfo[2] & (1 << 27)) != 0;
                const bool avx = (cpuInfo[2] & (1 << 28)) != 0;
                if (!osxsave || !avx) return false;
                const unsigned long long xcr0 = _xgetbv(0);
                if ((xcr0 & 0x6ull) != 0x6ull) return false;
                __cpuidex(cpuInfo, 7, 0);
                return (cpuInfo[1] & (1 << 5)) != 0;
            }();
            const auto hashRollingPage4kAvx2Body = [&](const uint8_t* p, UINT pageIdx,
                                                       uint64_t& outH0, uint64_t& outH1) noexcept {
                const uint64_t s0 = rollingEpochSalt ^ 0x9E3779B97F4A7C15ull;
                const uint64_t s1 = (rollingEpochSalt * 0xBF58476D1CE4E5B9ull) ^ 0x94D049BB133111EBull;
                const uint64_t s2 = 0xD6E8FEB86659FD93ull ^ uint64_t{pageIdx};
                const uint64_t s3 = 0xA0761D6478BD642Full ^ (uint64_t{pageIdx} << 32u);
                const __m256i kMul0 = _mm256_set1_epi64x(static_cast<long long>(0x9E3779B185EBCA87ull));
                const __m256i kMul1 = _mm256_set1_epi64x(static_cast<long long>(0xC2B2AE3D27D4EB4Full));
                __m256i v0 = _mm256_set_epi64x(
                    static_cast<long long>(s3), static_cast<long long>(s2),
                    static_cast<long long>(s1), static_cast<long long>(s0));
                __m256i v1 = _mm256_xor_si256(v0, kMul0);
                __m256i v2 = _mm256_xor_si256(v0, kMul1);
                __m256i v3 = _mm256_add_epi64(v1, kMul1);
                for (size_t off = 0u; off < 4096u; off += 128u) {
                    if (off + 512u < 4096u) {
                        _mm_prefetch(reinterpret_cast<const char*>(p + off + 512u), _MM_HINT_T0);
                    }
                    const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + off + 0u));
                    const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + off + 32u));
                    const __m256i d2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + off + 64u));
                    const __m256i d3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + off + 96u));
                    v0 = _mm256_xor_si256(v0, d0);
                    v1 = _mm256_xor_si256(v1, d1);
                    v2 = _mm256_xor_si256(v2, d2);
                    v3 = _mm256_xor_si256(v3, d3);
                    v0 = _mm256_add_epi64(_mm256_mul_epu32(v0, kMul0), _mm256_srli_epi64(v0, 32));
                    v1 = _mm256_add_epi64(_mm256_mul_epu32(v1, kMul1), _mm256_srli_epi64(v1, 32));
                    v2 = _mm256_add_epi64(_mm256_mul_epu32(v2, kMul0), _mm256_srli_epi64(v2, 32));
                    v3 = _mm256_add_epi64(_mm256_mul_epu32(v3, kMul1), _mm256_srli_epi64(v3, 32));
                }
                const __m256i f0 = _mm256_xor_si256(v0, _mm256_shuffle_epi32(v2, _MM_SHUFFLE(1, 0, 3, 2)));
                const __m256i f1 = _mm256_add_epi64(v1, _mm256_shuffle_epi32(v3, _MM_SHUFFLE(2, 3, 0, 1)));
                alignas(32) uint64_t lanes[8]{};
                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes + 0u), f0);
                _mm256_store_si256(reinterpret_cast<__m256i*>(lanes + 4u), f1);
                const uint64_t lo64 = lanes[0] ^ std::rotl(lanes[1], 19) ^ std::rotl(lanes[2], 37) ^ std::rotl(lanes[3], 53);
                const uint64_t hi64 = lanes[4] ^ std::rotl(lanes[5], 23) ^ std::rotl(lanes[6], 41) ^ std::rotl(lanes[7], 59);
                outH0 = SplitMix64(lo64 ^ SplitMix64(hi64 ^ rollingEpochSalt));
                outH1 = SplitMix64(hi64 ^ SplitMix64(lo64 ^ uint64_t{pageIdx}));
                if (outH0 == 0ull) outH0 = 1ull;
                outH1 &= ~3ull;
                if (outH1 == 0ull) outH1 = 4ull;
            };
#endif
            const auto hashRollingPage128 = [&](UINT pageIdx, uint64_t& outH0, uint64_t& outH1) noexcept {
                const uint8_t* p = basePtr + SIZE_T{pageIdx} * 4096u;
#if defined(_M_X64) || defined(__x86_64__)
                if (s_mirrorHasAvx2) {
                    hashRollingPage4kAvx2Body(p, pageIdx, outH0, outH1);
                    _mm256_zeroupper();
                    return;
                }
                const uint64_t s0 = rollingEpochSalt ^ 0x9E3779B97F4A7C15ull;
                const uint64_t s1 = (rollingEpochSalt * 0xBF58476D1CE4E5B9ull) ^ 0x94D049BB133111EBull;
                const uint64_t s2 = 0xD6E8FEB86659FD93ull ^ uint64_t{pageIdx};
                const uint64_t s3 = 0xA0761D6478BD642Full ^ (uint64_t{pageIdx} << 32u);
                uint64_t c0 = s0;
                uint64_t c1 = s1;
                uint64_t c2 = s2;
                uint64_t c3 = s3;
                for (size_t off = 0u; off < 4096u; off += 64u) {
                    uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                    uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
                    std::memcpy(&w0, p + off + 0u, 8u);
                    std::memcpy(&w1, p + off + 8u, 8u);
                    std::memcpy(&w2, p + off + 16u, 8u);
                    std::memcpy(&w3, p + off + 24u, 8u);
                    std::memcpy(&w4, p + off + 32u, 8u);
                    std::memcpy(&w5, p + off + 40u, 8u);
                    std::memcpy(&w6, p + off + 48u, 8u);
                    std::memcpy(&w7, p + off + 56u, 8u);
                    c0 = _mm_crc32_u64(c0, w0);
                    c1 = _mm_crc32_u64(c1, w1);
                    c2 = _mm_crc32_u64(c2, w2);
                    c3 = _mm_crc32_u64(c3, w3);
                    c0 = _mm_crc32_u64(c0, w4);
                    c1 = _mm_crc32_u64(c1, w5);
                    c2 = _mm_crc32_u64(c2, w6);
                    c3 = _mm_crc32_u64(c3, w7);
                }
                const uint64_t lo64 = (c0 & 0xFFFFFFFFull) | ((c2 & 0xFFFFFFFFull) << 32u);
                const uint64_t hi64 = (c1 & 0xFFFFFFFFull) | ((c3 & 0xFFFFFFFFull) << 32u);
                outH0 = SplitMix64(lo64 ^ SplitMix64(hi64 ^ rollingEpochSalt));
                outH1 = SplitMix64(hi64 ^ SplitMix64(lo64 ^ uint64_t{pageIdx}));
#else
                const uint64_t s0 = rollingEpochSalt ^ 0x9E3779B97F4A7C15ull;
                const uint64_t s1 = (rollingEpochSalt * 0xBF58476D1CE4E5B9ull) ^ 0x94D049BB133111EBull;
                const uint64_t s2 = 0xD6E8FEB86659FD93ull ^ uint64_t{pageIdx};
                const uint64_t s3 = 0xA0761D6478BD642Full ^ (uint64_t{pageIdx} << 32u);
                uint64_t a0 = s0, a1 = s1, a2 = s2, a3 = s3;
                for (size_t off = 0u; off < 4096u; off += 32u) {
                    uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                    std::memcpy(&w0, p + off + 0u, 8u);
                    std::memcpy(&w1, p + off + 8u, 8u);
                    std::memcpy(&w2, p + off + 16u, 8u);
                    std::memcpy(&w3, p + off + 24u, 8u);
                    a0 = std::rotl(a0 ^ w0, 27) * 0x9E3779B185EBCA87ull;
                    a1 = std::rotl(a1 + w1, 29) * 0xC2B2AE3D27D4EB4Full;
                    a2 = std::rotl(a2 ^ w2, 31) * 0x165667B19E3779F9ull;
                    a3 = std::rotl(a3 + w3, 25) * 0x85EBCA77C2B2AE63ull;
                }
                outH0 = SplitMix64(a0 ^ a2);
                outH1 = SplitMix64(a1 ^ a3);
#endif
                if (outH0 == 0ull) outH0 = 1ull;
                // Reserve low 2 bits of outH1 for page status tags:
                // bit 0 = has failed slot(s), bit 1 = has deferred-tex pending/evicted slot(s).
                outH1 &= ~3ull;
                if (outH1 == 0ull) outH1 = 4ull;
            };
            const auto processCandidateSlot = [&](UINT slot, const CpuMirrorToken* preReadTok) noexcept -> bool {
                const uint64_t prevSig = (slot < sigCount) ? sigs[slot].load(std::memory_order_relaxed) : 0ull;
                CpuMirrorToken tok{};
                if (preReadTok) tok = *preReadTok;
                else if (!ReadCpuMirrorSlotToken(*heap, slot, tok)) { curPageClean = false; return false; }
                const uint64_t sig = (tok.magic == kCpuMirrorTokenMagic) ? ComputeCpuMirrorTokenSig(tok) : 0ull;
                if (IsTokenSigMatched(tok, sig, prevSig)) {
                    return true;
                }
                // Match WriteWatch fast skip: deferred texture placeholders already
                // queued in deferredTexPendingBits_ are upgraded in O(pending) by
                // DrainDeferredTexPendingLocked; skip here so rollingHashes stay intact
                // and cold 64 KiB blocks arm PAGE_READONLY cleanly.
                if (isPublishedDeferredPlaceholder(slot, sig, prevSig)) {
                    return true;
                }
                if (sig != 0ull && prevSig == ComputeFailedTokenSig(sig)) {
                    if (!retryFailedSlots) {
                        curPageHasFailed = true;
                        return true;
                    }
                }
                const bool coldEvicted = sig != 0ull && prevSig == ComputeEvictedTokenSig(sig);
                if (coldEvicted && (deferredBudgetHit || !allowColdEvictRevival ||
                                    coldRevivedThisScan >= kMaxColdEvictedRevivalsPerScan)) {
                    // Cold-evicted slots must not tag curPageHasDeferredPend and trigger PresentX re-walks.
                    if (!hasDeferredNextCursor) {
                        nextCursor = slot;
                        hasDeferredNextCursor = true;
                    }
                    return true;
                }
                const bool allowColdCreate = !coldEvicted ||
                    (allowColdEvictRevival && coldRevivedThisScan < kMaxColdEvictedRevivalsPerScan);
                PendingRawEpochStamp resolvedStamp{};
                CpuMirrorToken effectiveTok = tok;
                const uint64_t pendingSeq = (sig != 0ull && IsPendingRawToken(tok)) ? tok.view.reserved : 0ull;
                if (pendingSeq != 0ull) {
                    CpuMirrorToken resolved{};
                    effectiveTok = ResolvePendingRawToken(
                        tok, allowColdCreate, resolved, nullptr, nullptr, &resolvedStamp)
                        ? resolved : CpuMirrorToken{};
                }
                const bool isNewDeferredTex = sig != 0ull && effectiveTok.magic == kCpuMirrorTokenMagic &&
                    UnpackKind(effectiveTok.kindAndGen) == kCpuMirrorKindDeferredUmaTex;
                if (isNewDeferredTex) {
                    if (!deferredBudgetHit) {
                        if (!hasStartQpc) { syncStartQpc = QpcNow(); hasStartQpc = true; }
                        if (deferredSyncedThisFrame >= kMaxBindlessDeferredPerFrame ||
                            (deferredSyncedThisFrame > 0u && (QpcNow() - syncStartQpc) >= kBindlessQpcBudgetTicks)) {
                            deferredBudgetHit = true;
                        }
                    }
                    if (deferredBudgetHit) {
                        // Still bind immediately if the texture is already cached in VRAM,
                        // and install the 1x1 neutral gray placeholder (never raw NULL 0,0,0,0)
                        // when uncached so YCbCr/YCoCg shaders never sample neon green (0,190,0).
                        if (SyncDirectMirroredSlot(*heap, slot, effectiveTok, sig, pendingSeq,
                                                   coldEvicted, /*allowDeferredTexCreate=*/false,
                                                   resolvedStamp.epoch, resolvedStamp.guardShard)) {
                            ++totalSynced;
                            cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                            return true;
                        }
                        if (!coldEvicted && pendingSeq != 0ull &&
                            tok.view.recordId == (kPendingRawRecordFlag | slot) &&
                            tok.view.encodedStride == static_cast<uint32_t>(heap->heapId_)) {
                            heap->SetDeferredTexPending(slot);
                        }
                        // Slots already queued in deferredTexPendingBits_ are drained in O(pending)
                        // by DrainDeferredTexPendingLocked; do not force full-page re-walks on PresentX.
                        if (!coldEvicted && !isDeferredTexPending(slot)) {
                            curPageHasDeferredPend = true;
                        }
                        if (!hasDeferredNextCursor) {
                            nextCursor = slot;
                            hasDeferredNextCursor = true;
                        }
                        return true;
                    }
                }
                if (SyncDirectMirroredSlot(*heap, slot, effectiveTok, sig, pendingSeq,
                                           coldEvicted, allowColdCreate,
                                           resolvedStamp.epoch, resolvedStamp.guardShard)) {
                    ++totalSynced;
                    cpuMirrorStats_.bindlessSlots.fetch_add(1ull, std::memory_order_relaxed);
                    if (isNewDeferredTex && allowColdCreate) ++deferredSyncedThisFrame;
                    if (coldEvicted && allowColdCreate) ++coldRevivedThisScan;
                } else {
                    const uint64_t afterSig = (slot < sigCount)
                        ? sigs[slot].load(std::memory_order_acquire) : 0ull;
                    if (sig != 0ull && afterSig == ComputeFailedTokenSig(sig)) {
                        curPageHasFailed = true;
                    } else if (isNewDeferredTex && !coldEvicted) {
                        if (!isDeferredTexPending(slot)) {
                            curPageHasDeferredPend = true;
                        }
                    } else if (coldEvicted) {
                        // Cold-evicted slots must not force PresentX full-page re-walks.
                    } else {
                        curPageClean = false;
                    }
                }
                return true;
            };
            const auto processAlignedPageSlots = [&](UINT activePageIdx, uint64_t pageH0, uint64_t pageH1) noexcept -> bool {
                curPageClean = true;
                curPageHasFailed = false;
                curPageHasDeferredPend = false;
                const UINT pageStartSlot = activePageIdx << 7u;
                const UINT pageEndSlot = pageStartSlot + 128u;
                UINT slot = pageStartSlot;
                while (slot < pageEndSlot) {
                    const UINT wordIdx = slot >> 6u;
                    const UINT blockEnd = (std::min)(pageEndSlot, (wordIdx + 1u) << 6u);
                    const uint64_t nzWord = (nzBits && wordIdx < nzWords)
                        ? nzBits[wordIdx].load(std::memory_order_acquire) : ~uint64_t{0};
                    if (validated && nzWord == 0ull && slotStride == sizeof(CpuMirrorToken)) {
                        const uint8_t* p = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                        while (slot + 4u <= blockEnd) {
                            uint32_t m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u;
                            std::memcpy(&m0, p + 0u, 4u);
                            std::memcpy(&m1, p + 32u, 4u);
                            std::memcpy(&m2, p + 64u, 4u);
                            std::memcpy(&m3, p + 96u, 4u);
                            if (((m0 == kCpuMirrorTokenMagic) | (m1 == kCpuMirrorTokenMagic) |
                                 (m2 == kCpuMirrorTokenMagic) | (m3 == kCpuMirrorTokenMagic)) != 0) {
                                CpuMirrorToken t{};
                                auto runDirect = [&](UINT s, const uint8_t* sp) noexcept -> bool {
                                    std::memcpy(&t, sp, sizeof(t));
                                    return processCandidateSlot(s, &t);
                                };
                                if ((m0 == kCpuMirrorTokenMagic && !runDirect(slot + 0u, p + 0u)) ||
                                    (m1 == kCpuMirrorTokenMagic && !runDirect(slot + 1u, p + 32u)) ||
                                    (m2 == kCpuMirrorTokenMagic && !runDirect(slot + 2u, p + 64u)) ||
                                    (m3 == kCpuMirrorTokenMagic && !runDirect(slot + 3u, p + 96u))) {
                                    rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                                    rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                                    return false;
                                }
                            }
                            p += 128u;
                            slot += 4u;
                        }
                        while (slot < blockEnd) {
                            uint32_t m = 0u;
                            std::memcpy(&m, p, 4u);
                            if (m == kCpuMirrorTokenMagic) {
                                CpuMirrorToken t{};
                                std::memcpy(&t, p, sizeof(t));
                                if (!processCandidateSlot(slot, &t)) {
                                    rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                                    rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                                    return false;
                                }
                            }
                            p += 32u;
                            ++slot;
                        }
                        continue;
                    }
                    if (validated && slotStride == sizeof(CpuMirrorToken)) {
                        const uint8_t* slotPtr = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                        for (; slot < blockEnd; ++slot, slotPtr += sizeof(CpuMirrorToken)) {
                            CpuMirrorToken tok{};
                            std::memcpy(&tok, slotPtr, sizeof(tok));
                            if (tok.magic != kCpuMirrorTokenMagic) {
                                if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull ||
                                    !sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                                CpuMirrorToken emptyTok{};
                                if (!processCandidateSlot(slot, &emptyTok)) {
                                    rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                                    rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                                    return false;
                                }
                                continue;
                            }
                            if (!processCandidateSlot(slot, &tok)) {
                                rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                                rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                                return false;
                            }
                        }
                        continue;
                    }
                    for (; slot < blockEnd; ++slot) {
                        const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                        uint32_t magic = 0u;
                        if (validated) std::memcpy(&magic, slotPtr, sizeof(magic));
                        else if (!descriptor_bridge_detail::SehCopyMemory(&magic, slotPtr, sizeof(magic))) return false;
                        if (magic != kCpuMirrorTokenMagic) {
                            if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull ||
                                !sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                continue;
                            }
                            CpuMirrorToken emptyTok{};
                            if (!processCandidateSlot(slot, &emptyTok)) {
                                rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                                rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                                return false;
                            }
                            continue;
                        }
                        if (!processCandidateSlot(slot, nullptr)) {
                            rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                            rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                            return false;
                        }
                    }
                }
                if (curPageClean) {
                    const uint64_t tag =
                        (curPageHasFailed ? 1ull : 0ull) | (curPageHasDeferredPend ? 2ull : 0ull);
                    rollingHashes[size_t{activePageIdx} * 2u + 0u].store(pageH0, std::memory_order_release);
                    rollingHashes[size_t{activePageIdx} * 2u + 1u].store(pageH1 | tag, std::memory_order_release);
                } else {
                    rollingHashes[size_t{activePageIdx} * 2u + 0u].store(0ull, std::memory_order_release);
                    rollingHashes[size_t{activePageIdx} * 2u + 1u].store(0ull, std::memory_order_release);
                }
                return true;
            };
            const auto scanSingleAlignedPage4k = [&](UINT activePageIdx, bool forceProcess,
                                                     bool& outMutated, bool& outClean,
                                                     bool& outHasFailed, bool& outHasDef) noexcept -> bool {
                ++mirrorPagesScannedLocal;
                uint64_t pageH0 = 0ull, pageH1 = 0ull;
                hashRollingPage128(activePageIdx, pageH0, pageH1);
                const uint64_t prev0 = rollingHashes[size_t{activePageIdx} * 2u + 0u].load(std::memory_order_acquire);
                const uint64_t prev1 = rollingHashes[size_t{activePageIdx} * 2u + 1u].load(std::memory_order_acquire);
                const bool hashMatched = (prev0 == pageH0 && (prev1 & ~3ull) == pageH1);
                outMutated = !hashMatched;
                if (hashMatched && !forceProcess) {
                    const uint64_t tag = prev1 & 3ull;
                    const bool needRetryFail = retryFailedSlots && ((tag & 1ull) != 0ull);
                    const bool needDefTex = allowDeferredUmaTex && !deferredBudgetHit && ((tag & 2ull) != 0ull);
                    if (!needRetryFail && !needDefTex) {
                        ++mirrorPagesSkippedLocal;
                        outClean = true;
                        outHasFailed = ((tag & 1ull) != 0ull);
                        outHasDef = ((tag & 2ull) != 0ull);
                        return true;
                    }
                }
                if (!processAlignedPageSlots(activePageIdx, pageH0, pageH1)) {
                    outClean = false;
                    outHasFailed = true;
                    outHasDef = false;
                    return false;
                }
                outClean = curPageClean;
                outHasFailed = curPageHasFailed;
                outHasDef = curPageHasDeferredPend;
                return true;
            };
            const auto scanRange = [&](UINT rangeBegin, UINT rangeEnd) noexcept -> bool {
                if (rangeBegin >= rangeEnd) return true;
                if (!validated && slotStride == sizeof(CpuMirrorToken)) {
                    std::array<CpuMirrorToken, 128u> chunk{};
                    for (UINT pos = rangeBegin; pos < rangeEnd; pos += 128u) {
                        const UINT chunkLen = (std::min)(128u, rangeEnd - pos);
                        if (!descriptor_bridge_detail::SehCopyMemory(
                                chunk.data(), basePtr + SIZE_T{pos} * slotStride,
                                SIZE_T{chunkLen} * sizeof(CpuMirrorToken))) return false;
                        for (UINT i = 0u; i < chunkLen; ++i) {
                            const UINT slot = pos + i;
                            if (chunk[i].magic != kCpuMirrorTokenMagic) {
                                const UINT w = slot >> 6u;
                                if ((nzBits && w < nzWords &&
                                     (nzBits[w].load(std::memory_order_acquire) & (uint64_t{1} << (slot & 63u))) == 0ull) ||
                                    !sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                            }
                            if (!processCandidateSlot(slot, &chunk[i])) return false;
                        }
                    }
                    return true;
                }
                UINT slot = rangeBegin;
                while (slot < rangeEnd) {
                    const bool alignedFullPage = rollingHashes != nullptr &&
                        ((slot & 127u) == 0u) && (slot + 128u <= rangeEnd);
                    if (alignedFullPage) {
                        bool pMut = false, pClean = false, pFail = false, pDef = false;
                        if (!scanSingleAlignedPage4k(slot >> 7u, false, pMut, pClean, pFail, pDef)) {
                            return false;
                        }
                        slot += 128u;
                        continue;
                    }
                    const UINT nextAlignedPage = (slot + 128u) & ~127u;
                    const UINT pageLimit = rollingHashes ? (std::min)(rangeEnd, nextAlignedPage) : rangeEnd;
                    while (slot < pageLimit) {
                        const UINT wordIdx = slot >> 6u;
                        const UINT blockEnd = (std::min)(pageLimit, (wordIdx + 1u) << 6u);
                        const uint64_t nzWord = (nzBits && wordIdx < nzWords)
                            ? nzBits[wordIdx].load(std::memory_order_acquire) : ~uint64_t{0};
                        if (validated && nzWord == 0ull && slotStride == sizeof(CpuMirrorToken)) {
                            const uint8_t* p = basePtr + SIZE_T{slot} * sizeof(CpuMirrorToken);
                            while (slot + 4u <= blockEnd) {
                                uint32_t m0 = 0u, m1 = 0u, m2 = 0u, m3 = 0u;
                                std::memcpy(&m0, p + 0u, 4u);
                                std::memcpy(&m1, p + 32u, 4u);
                                std::memcpy(&m2, p + 64u, 4u);
                                std::memcpy(&m3, p + 96u, 4u);
                                if (((m0 == kCpuMirrorTokenMagic) | (m1 == kCpuMirrorTokenMagic) |
                                     (m2 == kCpuMirrorTokenMagic) | (m3 == kCpuMirrorTokenMagic)) != 0) {
                                    if ((m0 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 0u, nullptr)) ||
                                        (m1 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 1u, nullptr)) ||
                                        (m2 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 2u, nullptr)) ||
                                        (m3 == kCpuMirrorTokenMagic && !processCandidateSlot(slot + 3u, nullptr))) {
                                        return false;
                                    }
                                }
                                p += 128u;
                                slot += 4u;
                            }
                            while (slot < blockEnd) {
                                uint32_t m = 0u;
                                std::memcpy(&m, p, 4u);
                                if (m == kCpuMirrorTokenMagic && !processCandidateSlot(slot, nullptr)) {
                                    return false;
                                }
                                p += 32u;
                                ++slot;
                            }
                            continue;
                        }
                        for (; slot < blockEnd; ++slot) {
                            const uint8_t* const slotPtr = basePtr + SIZE_T{slot} * slotStride;
                            uint32_t magic = 0u;
                            if (validated) std::memcpy(&magic, slotPtr, sizeof(magic));
                            else if (!descriptor_bridge_detail::SehCopyMemory(&magic, slotPtr, sizeof(magic))) return false;
                            if (magic != kCpuMirrorTokenMagic) {
                                if ((nzWord & (uint64_t{1} << (slot & 63u))) == 0ull ||
                                    !sigs || slot >= sigCount || sigs[slot].load(std::memory_order_relaxed) == 0ull) {
                                    continue;
                                }
                                CpuMirrorToken emptyTok{};
                                if (!processCandidateSlot(slot, &emptyTok)) {
                                    return false;
                                }
                                continue;
                            }
                            if (!processCandidateSlot(slot, nullptr)) {
                                return false;
                            }
                        }
                    }
                }
                return true;
            };

            // Hybrid ScarlettReadOnlyPageGuard cold-page tracking for placed mirrored heaps:
            // Full 64 KiB pages strictly contained inside [baseAddr, baseAddr + directBytes]
            // arm PAGE_READONLY after 2 quiet submits (4..32 submits exponential cooldown after
            // a VEH write fault) so cold clean pages skip hashing in O(1) with zero reads.
            constexpr uint64_t kRoPageBytes = 65536ull;
            const uint64_t heapEndAddr = baseAddr + static_cast<uint64_t>(directBytes);
            const uint64_t roFirstFullPage = (baseAddr + (kRoPageBytes - 1ull)) & ~(kRoPageBytes - 1ull);
            const uint64_t roLastFullPageExcl = heapEndAddr & ~(kRoPageBytes - 1ull);
            const bool useHybridRoGuard =
                validated &&
                slotStride == sizeof(CpuMirrorToken) &&
                rollingHashes != nullptr &&
                (baseAddr & 4095ull) == 0ull &&
                ScarlettReadOnlyPageGuard::IsEnabled() &&
                roLastFullPageExcl > roFirstFullPage;
            bool secondHalfOk = false;
            if (useHybridRoGuard) {
                const UINT roBlockCount = static_cast<UINT>((roLastFullPageExcl - roFirstFullPage) >> 16u);
                const UINT roFirstSlot = static_cast<UINT>((roFirstFullPage - baseAddr) / sizeof(CpuMirrorToken));
                const UINT roEndSlot = roFirstSlot + roBlockCount * 2048u;
                auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
                std::lock_guard<std::mutex> roLock(heap->mirrorRoMutex_);
                if (heap->mirrorRoBlocks_.size() != roBlockCount ||
                    heap->mirrorRoBasePage_ != roFirstFullPage) {
                    MirrorRoSectionEpochCache::Instance().Invalidate(heap->heapId_);
                    heap->DisarmMirrorRoGuardLocked();
                    try {
                        heap->mirrorRoBlocks_.assign(roBlockCount, Heap::MirrorRoBlockState{});
                        heap->mirrorRoBasePage_ = roFirstFullPage;
                        heap->mirrorRoLastFaultSeq_ = roGuard.CurrentFaultLogSeq();
                        heap->mirrorRoVerifiedXmemGen_ = curXmemGen;
                        const UINT dirtyWords = ((roBlockCount - 1u) >> 6u) + 1u;
                        std::unique_ptr<std::atomic<uint64_t>[]> bits(
                            new (std::nothrow) std::atomic<uint64_t>[dirtyWords]{});
                        if (bits) {
                            heap->mirrorRoForceDirtyWords_ = dirtyWords;
                            heap->mirrorRoForceDirtyBits_ = std::move(bits);
                            heap->mirrorRoForceDirtyBitsPtr_.store(
                                heap->mirrorRoForceDirtyBits_.get(), std::memory_order_release);
                        }
                    } catch (...) {
                        heap->DisarmMirrorRoGuardLocked();
                    }
                }
                if (heap->mirrorRoBlocks_.size() == roBlockCount) {
                    const bool globalClearChanged =
                        (curGlobalClearEpoch != heap->mirrorRoCheckedGlobalClearEpoch_);
                    const uint64_t curSigClearEpoch =
                        heap->mirrorRoSigClearEpoch_.load(std::memory_order_acquire);
                    const bool anySigCleared = (curSigClearEpoch != heap->mirrorRoObservedSigClearEpoch_);
                    auto* const forceDirtyBits =
                        heap->mirrorRoForceDirtyBitsPtr_.load(std::memory_order_acquire);
                    const UINT forceDirtyWords = heap->mirrorRoForceDirtyWords_;

                    const uint64_t preLoopFaultSeq = roGuard.CurrentFaultLogSeq();
                    uint64_t obsFaultSeq = heap->mirrorRoLastFaultSeq_;
                    bool noHeapRoFault = false;
                    bool anyArmStateChanged = false;
                    if (heap->mirrorRoArmedCount_ > 0ull && heap->mirrorRoFirstArmedPage_ != 0ull) {
                        std::array<uint64_t, 64u> faultPages{};
                        size_t faultCount = 0u;
                        const bool exactFaults = roGuard.CollectFaultPagesOverlapRangesSince(
                            heap->mirrorRoLastFaultSeq_,
                            heap->mirrorRoFirstArmedPage_, heap->mirrorRoLastArmedPage_,
                            heap->mirrorRoPeerFirstPage_, heap->mirrorRoPeerLastPage_,
                            faultPages, faultCount, &obsFaultSeq);
                        if (exactFaults) {
                            // Targeted disarm of ONLY the exact 1..N faulted 64 KiB block(s)
                            // so canUseUnarmedFastList stays active and skips all ~182 clean
                            // armed blocks in O(1) instead of falling back to a full 184-block scan!
                            for (size_t fi = 0u; fi < faultCount; ++fi) {
                                const uint64_t fPage = faultPages[fi];
                                if (fPage >= roFirstFullPage && fPage < roLastFullPageExcl) {
                                    const UINT bi = static_cast<UINT>((fPage - roFirstFullPage) >> 16u);
                                    if (bi < roBlockCount && heap->mirrorRoBlocks_[bi].armed != 0u) {
                                        auto& blk = heap->mirrorRoBlocks_[bi];
                                        blk.armed = 0u;
                                        blk.quietStreak = 0u;
                                        blk.ClearSecEpoch();
                                        if (blk.faultBackoff < 6u) ++blk.faultBackoff;
                                        anyArmStateChanged = true;
                                        if (mirrorProfOn) {
                                            cpuMirrorStats_.xrayMirrorScanFaultDisarms.fetch_add(1ull, std::memory_order_relaxed);
                                        }
                                    }
                                }
                                if (heap->mirrorRoPeerFirstPage_ != 0ull &&
                                    fPage >= heap->mirrorRoPeerFirstPage_ &&
                                    fPage <= heap->mirrorRoPeerLastPage_) {
                                    for (UINT bi = 0u; bi < roBlockCount; ++bi) {
                                        auto& blk = heap->mirrorRoBlocks_[bi];
                                        if (blk.armed != 0u && blk.peerPage == fPage) {
                                            blk.armed = 0u;
                                            blk.quietStreak = 0u;
                                            blk.ClearSecEpoch();
                                            if (blk.faultBackoff < 6u) ++blk.faultBackoff;
                                            anyArmStateChanged = true;
                                        }
                                    }
                                }
                            }
                            noHeapRoFault = true;
                            if (obsFaultSeq > heap->mirrorRoLastFaultSeq_) {
                                heap->mirrorRoLastFaultSeq_ = obsFaultSeq;
                            }
                        }
                    }

                    // Batched XMem mapping-generation revalidation for armed MEM_MAPPED blocks.
                    // Use lock-free whole-heap section-range epoch first, then per-block inline
                    // section-range epochs for multi-section heaps, falling back to batched XMem
                    // verification only for cold or touched sections.
                    if (heap->mirrorRoArmedCount_ > 0ull && curXmemGen != 0ull &&
                        heap->mirrorRoVerifiedXmemGen_ < curXmemGen) {
                        if (MirrorRoSectionEpochCache::Instance().TryCheckUnchanged(
                                heap->heapId_, roFirstFullPage, roLastFullPageExcl)) {
                            for (UINT bi = 0u; bi < roBlockCount; ++bi) {
                                auto& blk = heap->mirrorRoBlocks_[bi];
                                if (blk.armed == 1u && blk.physicalId != 0ull &&
                                    blk.observedGlobalMapGen < curXmemGen) {
                                    blk.observedGlobalMapGen = curXmemGen;
                                }
                            }
                            heap->mirrorRoVerifiedXmemGen_ = curXmemGen;
                        } else {
                            bool anyXmemRevalDisarmed = false;
                            constexpr size_t kCheckBatchMax = ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
                            std::array<ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock, kCheckBatchMax> chkBatch{};
                            std::array<uint8_t, kCheckBatchMax> chkStillClean{};
                            std::array<uint64_t, kCheckBatchMax> chkNewGen{};
                            for (UINT bi = 0u; bi < roBlockCount; ) {
                                auto& blk = heap->mirrorRoBlocks_[bi];
                                if (blk.armed != 1u || blk.physicalId == 0ull ||
                                    blk.observedGlobalMapGen >= curXmemGen) {
                                    ++bi;
                                    continue;
                                }
                                if (blk.secEpochSlotId != 0u) {
                                    const bool roClean =
                                        roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                                        (blk.peerPage == 0ull ||
                                         roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch));
                                    if (!roClean) {
                                        blk.armed = 0u;
                                        blk.quietStreak = 0u;
                                        blk.ClearSecEpoch();
                                        anyArmStateChanged = true;
                                        anyXmemRevalDisarmed = true;
                                        ++bi;
                                        continue;
                                    }
                                    if (IsRoBlockInlineSecEpochUnchanged(blk)) {
                                        blk.observedGlobalMapGen = curXmemGen;
                                        ++bi;
                                        continue;
                                    }
                                    blk.ClearSecEpoch();
                                }
                                const bool batchable =
                                    (blk.aliasCount == 1u && blk.peerPage == 0ull) ||
                                    (blk.aliasCount == 2u && blk.peerPage >= 0x10000ull);
                                if (batchable && blk.aliasSetHash != 0ull) {
                                    size_t runLen = 0u;
                                    const uint64_t runStart = blk.primaryPage;
                                    while (bi + runLen < roBlockCount && runLen < kCheckBatchMax) {
                                        const auto& nb = heap->mirrorRoBlocks_[bi + runLen];
                                        const bool nbBatch =
                                            (nb.aliasCount == 1u && nb.peerPage == 0ull) ||
                                            (nb.aliasCount == 2u && nb.peerPage >= 0x10000ull);
                                        if (nb.armed != 1u || nb.physicalId == 0ull ||
                                            !nbBatch || nb.aliasSetHash == 0ull ||
                                            nb.observedGlobalMapGen >= curXmemGen ||
                                            nb.secEpochSlotId != 0u ||
                                            nb.primaryPage != runStart + (uint64_t{runLen} << 16u)) {
                                            break;
                                        }
                                        chkBatch[runLen] = ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock{
                                            nb.primaryPage, nb.pfnSlot, nb.roEpoch,
                                            nb.physicalId, nb.sectionMapEpoch, nb.aliasSetHash,
                                            nb.observedGlobalMapGen, nb.peerPage, static_cast<uint32_t>(nb.aliasCount)};
                                        ++runLen;
                                    }
                                    if (runLen >= 2u) {
                                        const size_t checked = roGuard.VerifyContiguousXmemSingleAliasRunClean(
                                            std::span<const ScarlettReadOnlyPageGuard::ContiguousXmemCheckBlock>(
                                                chkBatch.data(), runLen),
                                            curXmemGen,
                                            std::span<uint8_t>(chkStillClean.data(), runLen),
                                            std::span<uint64_t>(chkNewGen.data(), runLen));
                                        bool allRunClean = (checked == runLen);
                                        bool anyRunNeedsSec = false;
                                        uint64_t uniformRunGen = (runLen > 0u) ? chkNewGen[0] : 0ull;
                                        for (size_t k = 0u; k < runLen; ++k) {
                                            auto& nb = heap->mirrorRoBlocks_[bi + k];
                                            if (k < checked && chkStillClean[k] != 0u) {
                                                if (chkNewGen[k] > nb.observedGlobalMapGen) {
                                                    nb.observedGlobalMapGen = chkNewGen[k];
                                                }
                                                if (chkNewGen[k] != uniformRunGen) {
                                                    uniformRunGen = 0ull;
                                                }
                                                if (nb.secEpochQueryFailed == 0u) {
                                                    anyRunNeedsSec = true;
                                                }
                                            } else {
                                                allRunClean = false;
                                                nb.armed = 0u;
                                                nb.quietStreak = 0u;
                                                nb.ClearSecEpoch();
                                                anyArmStateChanged = true;
                                                anyXmemRevalDisarmed = true;
                                            }
                                        }
                                        MirrorXMemSectionRangeEpoch runTok{};
                                        const bool haveRunTok =
                                            allRunClean && anyRunNeedsSec && uniformRunGen != 0ull &&
                                            QueryMirrorXMemSectionRangeEpoch(runStart, uint64_t{runLen} << 16u, runTok) &&
                                            runTok.chunkCount >= 1u && runTok.mappingGen == uniformRunGen;
                                        for (size_t k = 0u; k < runLen; ++k) {
                                            if (k >= checked || chkStillClean[k] == 0u) continue;
                                            auto& nb = heap->mirrorRoBlocks_[bi + k];
                                            if (haveRunTok) {
                                                StoreRoBlockInlineSecEpoch(nb, runTok);
                                            } else if (nb.secEpochQueryFailed == 0u) {
                                                nb.secEpochQueryFailed = 1u;
                                            }
                                        }
                                        bi += static_cast<UINT>(runLen);
                                        continue;
                                    }
                                }
                                uint64_t obsGen = blk.observedGlobalMapGen;
                                const bool clean = roGuard.IsXmemMappedPageStillClean(
                                    blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                                    blk.physicalId, blk.sectionMapEpoch,
                                    static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen);
                                if (clean) {
                                    if (obsGen > blk.observedGlobalMapGen) {
                                        blk.observedGlobalMapGen = obsGen;
                                    }
                                } else {
                                    blk.armed = 0u;
                                    blk.quietStreak = 0u;
                                    blk.ClearSecEpoch();
                                    anyArmStateChanged = true;
                                    anyXmemRevalDisarmed = true;
                                }
                                ++bi;
                            }
                            heap->mirrorRoVerifiedXmemGen_ = curXmemGen;
                            if (!anyXmemRevalDisarmed) {
                                if (!heap->mirrorRoWholeEpochFailed_) {
                                    MirrorXMemSectionRangeEpoch freshTok{};
                                    if (QueryMirrorXMemSectionRangeEpoch(
                                            roFirstFullPage, roLastFullPageExcl - roFirstFullPage, freshTok)) {
                                        MirrorRoSectionEpochCache::Instance().Store(
                                            heap->heapId_, roFirstFullPage, roLastFullPageExcl, freshTok);
                                    } else {
                                        heap->mirrorRoWholeEpochFailed_ = true;
                                    }
                                }
                            } else {
                                heap->mirrorRoWholeEpochFailed_ = false;
                                MirrorRoSectionEpochCache::Instance().Invalidate(heap->heapId_);
                            }
                        }
                    }

                    // Rebuild the lightweight block summary (<= 512 entries) immediately whenever
                    // targeted fault disarm or XMem revalidation disarmed any block, so
                    // mirrorRoUnarmedIndices_ contains every newly-disarmed block and
                    // canUseUnarmedFastList skips all remaining clean armed blocks in O(1).
                    const auto rebuildMirrorRoSummary = [&](bool publishProofs) noexcept {
                        uint64_t armedCnt = 0ull;
                        uint64_t minPrim = UINT64_MAX, maxPrim = 0ull;
                        uint64_t minPeer = UINT64_MAX, maxPeer = 0ull;
                        heap->mirrorRoUnarmedIndices_.clear();
                        heap->mirrorRoArmedFailIndices_.clear();
                        heap->mirrorRoArmedDefIndices_.clear();
                        bool summaryOk = true;
                        for (UINT bi = 0u; bi < static_cast<UINT>(heap->mirrorRoBlocks_.size()); ++bi) {
                            const auto& blk = heap->mirrorRoBlocks_[bi];
                            if (blk.armed == 0u) {
                                try {
                                    heap->mirrorRoUnarmedIndices_.push_back(bi);
                                } catch (...) {
                                    summaryOk = false;
                                }
                                continue;
                            }
                            ++armedCnt;
                            if (blk.hasFailedSubPage != 0u) {
                                try {
                                    heap->mirrorRoArmedFailIndices_.push_back(bi);
                                } catch (...) {
                                    summaryOk = false;
                                }
                            }
                            if (blk.hasDeferredSubPage != 0u) {
                                try {
                                    heap->mirrorRoArmedDefIndices_.push_back(bi);
                                } catch (...) {
                                    summaryOk = false;
                                }
                            }
                            if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
                            if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
                            if (blk.peerPage >= 0x10000ull) {
                                if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                                if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
                            }
                        }
                        heap->mirrorRoArmedCount_ = armedCnt;
                        heap->mirrorRoSummaryValid_ = summaryOk;
                        heap->mirrorRoFirstArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? minPrim : 0ull;
                        heap->mirrorRoLastArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? maxPrim : 0ull;
                        heap->mirrorRoPeerFirstPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? minPeer : 0ull;
                        heap->mirrorRoPeerLastPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? maxPeer : 0ull;
                        if (publishProofs) {
                            heap->PublishMirrorRoProofsLocked();
                        }
                    };
                    if (anyArmStateChanged) {
                        rebuildMirrorRoSummary(/*publishProofs=*/true);
                        anyArmStateChanged = false;
                    }

                    // Scan any sub-64K unaligned head prefix before roFirstFullPage.
                    bool roScanOk = (roFirstSlot == 0u) || scanRange(0u, roFirstSlot);
                    bool anyArmedTagChanged = false;
                    static thread_local std::vector<UINT> readyToArm;
                    readyToArm.clear();
                    const UINT startBlock = (allowDeferredUmaTex && startCursor >= roFirstSlot && startCursor < roEndSlot)
                        ? ((startCursor - roFirstSlot) >> 11u)
                        : 0u;

                    // Shared tagged-armed sub-page scan for the fast-list and full-scan
                    // armed branches: armed PAGE_READONLY page bytes are immutable, so a
                    // stored rolling hash is reused directly without re-hashing when the
                    // page tag overlaps wantTag; a page without a stored hash falls back
                    // to scanSingleAlignedPage4k. Only the fail/def summary and scan
                    // counters are accumulated here; per-block tag publication, visited
                    // bits, the RO guard checks and the global-clear/force-dirty full
                    // scans stay at the callers. Returns false on the same page that
                    // processAlignedPageSlots/scanSingleAlignedPage4k failed on, without
                    // folding that page into the summary.
                    const auto scanTaggedArmedBlock4kPages =
                        [&](UINT blkFirst4k, uint64_t wantTag, bool& blkHasFail, bool& blkHasDef) noexcept -> bool {
                        for (UINT sp = 0u; sp < 16u; ++sp) {
                            const UINT pIdx = blkFirst4k + sp;
                            const uint64_t prev0 =
                                rollingHashes[size_t{pIdx} * 2u + 0u].load(std::memory_order_acquire);
                            const uint64_t prev1 =
                                rollingHashes[size_t{pIdx} * 2u + 1u].load(std::memory_order_acquire);
                            const uint64_t tag = prev1 & 3ull;
                            if ((tag & wantTag) == 0ull) {
                                ++mirrorPagesScannedLocal;
                                ++mirrorPagesSkippedLocal;
                                blkHasFail |= ((tag & 1ull) != 0ull);
                                blkHasDef |= ((tag & 2ull) != 0ull);
                                continue;
                            }
                            if (prev0 != 0ull && (prev1 & ~3ull) != 0ull) {
                                ++mirrorPagesScannedLocal;
                                if (!processAlignedPageSlots(pIdx, prev0, prev1 & ~3ull)) {
                                    return false;
                                }
                                blkHasFail |= curPageHasFailed;
                                blkHasDef |= curPageHasDeferredPend;
                            } else {
                                bool pMut = false, pClean = false, pFail = false, pDef = false;
                                if (!scanSingleAlignedPage4k(pIdx, false, pMut, pClean, pFail, pDef)) {
                                    return false;
                                }
                                blkHasFail |= pFail;
                                blkHasDef |= pDef;
                            }
                        }
                        return true;
                    };

                    // O(unarmed + dirty/tagged) fast path: when zero VEH faults overlapped armed
                    // blocks and no global clear happened, skip ALL clean armed 64 KiB blocks in
                    // O(1) -- handling per-block forceDirtyBits, failed-retry armed blocks, and
                    // deferred-tex armed blocks directly in O(k) before scanning unarmed blocks!
                    const bool canUseUnarmedFastList =
                        roScanOk &&
                        noHeapRoFault &&
                        heap->mirrorRoSummaryValid_ &&
                        heap->mirrorRoArmedCount_ > 0ull &&
                        !globalClearChanged &&
                        roBlockCount <= 1024u;
                    if (canUseUnarmedFastList) {
                        if (mirrorProfOn) {
                            cpuMirrorStats_.xrayMirrorScanFast.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        uint64_t visitedArmedBits[16]{};
                        uint64_t unarmedForceDirtyBits[16]{};
                        uint64_t visitedArmedCount = 0ull;
                        const auto markArmedVisited = [&](UINT bi) noexcept -> bool {
                            const UINT w = bi >> 6u;
                            const uint64_t m = uint64_t{1} << (bi & 63u);
                            if ((visitedArmedBits[w] & m) != 0ull) return false;
                            visitedArmedBits[w] |= m;
                            ++visitedArmedCount;
                            return true;
                        };
                        if (anySigCleared && forceDirtyBits != nullptr) {
                            const UINT words = (std::min)(forceDirtyWords, 16u);
                            for (UINT bw = 0u; roScanOk && bw < words; ++bw) {
                                uint64_t bits = forceDirtyBits[bw].exchange(0ull, std::memory_order_acq_rel);
                                while (roScanOk && bits != 0ull) {
                                    const UINT bi = (bw << 6u) + static_cast<UINT>(std::countr_zero(bits));
                                    bits &= bits - 1ull;
                                    if (bi >= roBlockCount) continue;
                                    auto& blk = heap->mirrorRoBlocks_[bi];
                                    if (blk.armed == 0u) {
                                        unarmedForceDirtyBits[bw] |= (uint64_t{1} << (bi & 63u));
                                        continue;
                                    }
                                    if (!markArmedVisited(bi)) continue;
                                    if (mirrorProfOn) {
                                        cpuMirrorStats_.xrayMirrorScanForceDirtyBlocks.fetch_add(1ull, std::memory_order_relaxed);
                                    }
                                    const UINT blkFirst4k = (roFirstSlot >> 7u) + (bi << 4u);
                                    bool blkHasFail = false;
                                    bool blkHasDef = false;
                                    for (UINT sp = 0u; sp < 16u; ++sp) {
                                        bool pMut = false, pClean = false, pFail = false, pDef = false;
                                        if (!scanSingleAlignedPage4k(
                                                blkFirst4k + sp, true, pMut, pClean, pFail, pDef)) {
                                            roScanOk = false;
                                            break;
                                        }
                                        blkHasFail |= pFail;
                                        blkHasDef |= pDef;
                                    }
                                    const uint8_t newFail = blkHasFail ? 1u : 0u;
                                    const uint8_t newDef = blkHasDef ? 1u : 0u;
                                    if (blk.hasFailedSubPage != newFail || blk.hasDeferredSubPage != newDef) {
                                        blk.hasFailedSubPage = newFail;
                                        blk.hasDeferredSubPage = newDef;
                                        anyArmedTagChanged = true;
                                    }
                                }
                                if (!roScanOk && bits != 0ull) {
                                    forceDirtyBits[bw].fetch_or(bits, std::memory_order_acq_rel);
                                }
                            }
                        }
                        const auto visitTaggedArmedBlock = [&](UINT bi) noexcept {
                            if (!roScanOk || bi >= roBlockCount) return;
                            auto& blk = heap->mirrorRoBlocks_[bi];
                            if (blk.armed == 0u) return;
                            const bool needRetry = retryFailedSlots && (blk.hasFailedSubPage != 0u);
                            const bool needDef =
                                allowDeferredUmaTex && !deferredBudgetHit && (blk.hasDeferredSubPage != 0u);
                            if (!needRetry && !needDef) return;
                            if (!markArmedVisited(bi)) return;
                            const UINT blkFirst4k = (roFirstSlot >> 7u) + (bi << 4u);
                            const uint64_t wantTag =
                                (needRetry ? 1ull : 0ull) | (needDef ? 2ull : 0ull);
                            bool blkHasFail = false;
                            bool blkHasDef = false;
                            if (!scanTaggedArmedBlock4kPages(blkFirst4k, wantTag, blkHasFail, blkHasDef)) {
                                roScanOk = false;
                            }
                            const uint8_t newFail = blkHasFail ? 1u : 0u;
                            const uint8_t newDef = blkHasDef ? 1u : 0u;
                            if (blk.hasFailedSubPage != newFail || blk.hasDeferredSubPage != newDef) {
                                blk.hasFailedSubPage = newFail;
                                blk.hasDeferredSubPage = newDef;
                                anyArmedTagChanged = true;
                            }
                        };
                        if (roScanOk && retryFailedSlots && !heap->mirrorRoArmedFailIndices_.empty()) {
                            for (UINT bi : heap->mirrorRoArmedFailIndices_) {
                                visitTaggedArmedBlock(bi);
                                if (!roScanOk) break;
                            }
                        }
                        if (roScanOk && allowDeferredUmaTex && !deferredBudgetHit &&
                            !heap->mirrorRoArmedDefIndices_.empty()) {
                            for (UINT bi : heap->mirrorRoArmedDefIndices_) {
                                visitTaggedArmedBlock(bi);
                                if (!roScanOk) break;
                            }
                        }
                        const uint64_t skippedArmed = (heap->mirrorRoArmedCount_ > visitedArmedCount)
                            ? (heap->mirrorRoArmedCount_ - visitedArmedCount)
                            : 0ull;
                        mirrorPagesScannedLocal += skippedArmed * 16ull;
                        mirrorPagesSkippedLocal += skippedArmed * 16ull;
                        if (mirrorProfOn) {
                            mirrorRoBlocksVisitedLocal += heap->mirrorRoArmedCount_;
                            mirrorRoBlocksSkippedLocal += skippedArmed;
                        }
                        struct MirrorBackedOffSkipCache {
                            enum : size_t { kSlots = 256u, kMask = kSlots - 1u };
                            struct Slot { uint64_t page64k = 0ull; uint64_t untilTick = 0ull; };
                            std::array<Slot, kSlots> slots{};
                            bool IsSkipped(uint64_t page64k, uint64_t nowTick) const noexcept {
                                const auto& s = slots[static_cast<size_t>(((page64k >> 16u) * 0x9E3779B97F4A7C15ull) >> 56u) & kMask];
                                return s.page64k == page64k && nowTick < s.untilTick;
                            }
                            void MarkSkipped(uint64_t page64k, uint64_t untilTick) noexcept {
                                auto& s = slots[static_cast<size_t>(((page64k >> 16u) * 0x9E3779B97F4A7C15ull) >> 56u) & kMask];
                                s.page64k = page64k;
                                s.untilTick = untilTick;
                            }
                        };
                        static thread_local MirrorBackedOffSkipCache tlsMirrorBackedOffSkip{};
                        const uint64_t mirrorArmNowTick = heap->mirrorRoUnarmedIndices_.empty() ? 0ull : ::GetTickCount64();
                        for (UINT bi : heap->mirrorRoUnarmedIndices_) {
                            if (!roScanOk) break;
                            if (bi >= roBlockCount) continue;
                            auto& blk = heap->mirrorRoBlocks_[bi];
                            if (blk.armed != 0u) continue;
                            const bool blkForceDirty =
                                ((unarmedForceDirtyBits[bi >> 6u] & (uint64_t{1} << (bi & 63u))) != 0ull);
                            const UINT blkFirst4k = (roFirstSlot >> 7u) + (bi << 4u);
                            if (mirrorProfOn) ++mirrorRoBlocksVisitedLocal;
                            bool blkMutated = false;
                            bool blkAllClean = true;
                            bool blkHasFail = false;
                            bool blkHasDef = false;
#if defined(_M_X64) || defined(__x86_64__)
                            if (s_mirrorHasAvx2 && !blkForceDirty) {
                                // Hash all 16 x 4 KiB sub-pages in a single AVX2 region (one vzeroupper per 64 KiB block!).
                                uint64_t h0s[16]{};
                                uint64_t h1s[16]{};
                                const uint8_t* const blkPtr = basePtr + SIZE_T{blkFirst4k} * 4096u;
                                for (UINT sp = 0u; sp < 16u; ++sp) {
                                    hashRollingPage4kAvx2Body(blkPtr + SIZE_T{sp} * 4096u, blkFirst4k + sp, h0s[sp], h1s[sp]);
                                }
                                _mm256_zeroupper();
                                for (UINT sp = 0u; sp < 16u; ++sp) {
                                    const UINT pIdx = blkFirst4k + sp;
                                    ++mirrorPagesScannedLocal;
                                    const uint64_t prev0 = rollingHashes[size_t{pIdx} * 2u + 0u].load(std::memory_order_acquire);
                                    const uint64_t prev1 = rollingHashes[size_t{pIdx} * 2u + 1u].load(std::memory_order_acquire);
                                    const bool hashMatched = (prev0 == h0s[sp] && (prev1 & ~3ull) == h1s[sp]);
                                    if (hashMatched) {
                                        const uint64_t tag = prev1 & 3ull;
                                        const bool needRetryFail = retryFailedSlots && ((tag & 1ull) != 0ull);
                                        const bool needDefTex = allowDeferredUmaTex && !deferredBudgetHit && ((tag & 2ull) != 0ull);
                                        if (!needRetryFail && !needDefTex) {
                                            ++mirrorPagesSkippedLocal;
                                            blkHasFail |= ((tag & 1ull) != 0ull);
                                            blkHasDef |= ((tag & 2ull) != 0ull);
                                            continue;
                                        }
                                    } else {
                                        blkMutated = true;
                                    }
                                    if (!processAlignedPageSlots(pIdx, h0s[sp], h1s[sp])) {
                                        roScanOk = false;
                                        blkAllClean = false;
                                        blkHasFail = true;
                                        break;
                                    }
                                    blkAllClean &= curPageClean;
                                    blkHasFail |= curPageHasFailed;
                                    blkHasDef |= curPageHasDeferredPend;
                                }
                            } else
#endif
                            {
                                for (UINT sp = 0u; sp < 16u; ++sp) {
                                    bool pMut = false, pClean = false, pFail = false, pDef = false;
                                    if (!scanSingleAlignedPage4k(
                                            blkFirst4k + sp, blkForceDirty, pMut, pClean, pFail, pDef)) {
                                        roScanOk = false;
                                        blkAllClean = false;
                                        break;
                                    }
                                    blkMutated |= pMut;
                                    blkAllClean &= pClean;
                                    blkHasFail |= pFail;
                                    blkHasDef |= pDef;
                                }
                            }
                            blk.hasFailedSubPage = blkHasFail ? 1u : 0u;
                            blk.hasDeferredSubPage = blkHasDef ? 1u : 0u;
                            if (blkMutated || !blkAllClean) {
                                blk.quietStreak = 0u;
                            } else {
                                if (blk.quietStreak < 255u) {
                                    ++blk.quietStreak;
                                }
                                const uint8_t reqQuiet = (blk.faultBackoff == 0u)
                                    ? uint8_t{2u}
                                    : static_cast<uint8_t>((std::min<uint32_t>)(
                                          128u, 4u << static_cast<uint32_t>((std::min<uint8_t>)(blk.faultBackoff - 1u, 5u))));
                                const uint64_t blkPageVa = roFirstFullPage + (uint64_t{bi} << 16u);
                                if (blk.unarmable == 0u && blk.quietStreak >= reqQuiet &&
                                    !tlsMirrorBackedOffSkip.IsSkipped(blkPageVa, mirrorArmNowTick)) {
                                    const auto pgSt = roGuard.QueryPageState(blkPageVa);
                                    if (pgSt.backedOff && !pgSt.backoffCooldownElapsed) {
                                        tlsMirrorBackedOffSkip.MarkSkipped(blkPageVa, mirrorArmNowTick + 2000ull);
                                    } else if (pgSt.faultCooldownActive) {
                                        tlsMirrorBackedOffSkip.MarkSkipped(blkPageVa, mirrorArmNowTick + 50ull);
                                    } else {
                                        try { readyToArm.push_back(bi); } catch (...) {}
                                    }
                                }
                            }
                        }
                    } else {
                        if (mirrorProfOn) {
                            cpuMirrorStats_.xrayMirrorScanFull.fetch_add(1ull, std::memory_order_relaxed);
                        }
                    for (UINT step = 0u; roScanOk && step < roBlockCount; ++step) {
                        const UINT bi = (startBlock + step) % roBlockCount;
                        auto& blk = heap->mirrorRoBlocks_[bi];
                        const UINT blkFirst4k = (roFirstSlot >> 7u) + (bi << 4u);
                        if (mirrorProfOn) ++mirrorRoBlocksVisitedLocal;

                        bool forceDirtyBit = false;
                        if (anySigCleared && forceDirtyBits != nullptr) {
                            const UINT bw = bi >> 6u;
                            if (bw < forceDirtyWords) {
                                const uint64_t mask = uint64_t{1} << (bi & 63u);
                                if ((forceDirtyBits[bw].load(std::memory_order_acquire) & mask) != 0ull) {
                                    forceDirtyBits[bw].fetch_and(~mask, std::memory_order_acq_rel);
                                    forceDirtyBit = true;
                                }
                            }
                        }

                        if (blk.armed != 0u) {
                            bool stillArmed = noHeapRoFault;
                            if (!stillArmed) {
                                stillArmed = (blk.armed == 2u)
                                    ? roGuard.IsPrivatePageStillClean(
                                          blk.primaryPage, blk.privateAllocBase, blk.roEpoch)
                                    : (roGuard.IsPageStillClean(
                                           blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                                       (blk.peerPage == 0ull ||
                                        roGuard.IsPageStillClean(
                                            blk.peerPage, blk.pfnSlot, blk.roEpoch)));
                            }
                            if (stillArmed) {
                                const bool needRetry = retryFailedSlots && (blk.hasFailedSubPage != 0u);
                                const bool needDef =
                                    allowDeferredUmaTex && !deferredBudgetHit && (blk.hasDeferredSubPage != 0u);
                                if (!globalClearChanged && !forceDirtyBit && !needRetry && !needDef) {
                                    mirrorPagesScannedLocal += 16ull;
                                    mirrorPagesSkippedLocal += 16ull;
                                    if (mirrorProfOn) ++mirrorRoBlocksSkippedLocal;
                                    continue;
                                }
                                // Armed page bytes are immutable while PAGE_READONLY holds:
                                // if only retry/deferredTex triggered, visit ONLY tagged 4 KiB sub-pages!
                                bool blkHasFail = false;
                                bool blkHasDef = false;
                                if (!globalClearChanged && !forceDirtyBit) {
                                    const uint64_t wantTag =
                                        (needRetry ? 1ull : 0ull) | (needDef ? 2ull : 0ull);
                                    if (!scanTaggedArmedBlock4kPages(blkFirst4k, wantTag, blkHasFail, blkHasDef)) {
                                        roScanOk = false;
                                    }
                                } else {
                                    for (UINT sp = 0u; sp < 16u; ++sp) {
                                        bool pMut = false, pClean = false, pFail = false, pDef = false;
                                        if (!scanSingleAlignedPage4k(
                                                blkFirst4k + sp, forceDirtyBit, pMut, pClean, pFail, pDef)) {
                                            roScanOk = false;
                                            break;
                                        }
                                        blkHasFail |= pFail;
                                        blkHasDef |= pDef;
                                    }
                                }
                                const uint8_t newFail = blkHasFail ? 1u : 0u;
                                const uint8_t newDef = blkHasDef ? 1u : 0u;
                                if (blk.hasFailedSubPage != newFail || blk.hasDeferredSubPage != newDef) {
                                    blk.hasFailedSubPage = newFail;
                                    blk.hasDeferredSubPage = newDef;
                                    anyArmedTagChanged = true;
                                }
                                continue;
                            }
                            // VEH write fault (or external disarm) hit this 64 KiB block:
                            // fall through to unarmed 4 KiB rolling-hash scan with exponential cooldown.
                            blk.armed = 0u;
                            blk.quietStreak = 0u;
                            blk.ClearSecEpoch();
                            if (blk.faultBackoff < 6u) {
                                ++blk.faultBackoff;
                            }
                            anyArmStateChanged = true;
                        }

                        // Unarmed block: scan all 16 x 4 KiB sub-pages via SSE2 rolling hash.
                        bool blkMutated = false;
                        bool blkAllClean = true;
                        bool blkHasFail = false;
                        bool blkHasDef = false;
                        for (UINT sp = 0u; sp < 16u; ++sp) {
                            bool pMut = false, pClean = false, pFail = false, pDef = false;
                            if (!scanSingleAlignedPage4k(
                                    blkFirst4k + sp, forceDirtyBit, pMut, pClean, pFail, pDef)) {
                                roScanOk = false;
                                blkAllClean = false;
                                break;
                            }
                            blkMutated |= pMut;
                            blkAllClean &= pClean;
                            blkHasFail |= pFail;
                            blkHasDef |= pDef;
                        }
                        blk.hasFailedSubPage = blkHasFail ? 1u : 0u;
                        blk.hasDeferredSubPage = blkHasDef ? 1u : 0u;
                        if (blkMutated || !blkAllClean) {
                            blk.quietStreak = 0u;
                        } else {
                            if (blk.quietStreak < 255u) {
                                ++blk.quietStreak;
                            }
                            const uint8_t reqQuiet = (blk.faultBackoff == 0u)
                                ? uint8_t{2u}
                                : static_cast<uint8_t>((std::min<uint32_t>)(
                                      128u, 4u << static_cast<uint32_t>((std::min<uint8_t>)(blk.faultBackoff - 1u, 5u))));
                            if (blk.unarmable == 0u && blk.quietStreak >= reqQuiet) {
                                try { readyToArm.push_back(bi); } catch (...) {}
                            }
                        }
                    }
                    }

                    // Scan any sub-64K tail after roLastFullPageExcl.
                    if (roScanOk && roEndSlot < scanSlots) {
                        roScanOk = scanRange(roEndSlot, scanSlots);
                    }

                    // Batched contiguous PAGE_READONLY arming + post-arm linearizability re-hash.
                    if (roScanOk && !readyToArm.empty()) {
                        if (readyToArm.size() > 1u) {
                            std::sort(readyToArm.begin(), readyToArm.end());
                        }
                        constexpr uint32_t kMaxMirrorArmSyscallsPerSubmit = 8u;
                        constexpr size_t kArmBatchMax = ScarlettReadOnlyPageGuard::kMaxBatchArmPages;
                        std::array<ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof, kArmBatchMax> armProofs{};
                        uint32_t armBudget = kMaxMirrorArmSyscallsPerSubmit;
                        static thread_local std::vector<UINT> newlyArmedBlocks;
                        newlyArmedBlocks.clear();

                        for (size_t ri = 0u; ri < readyToArm.size() && armBudget > 0u; ) {
                            const UINT firstBi = readyToArm[ri];
                            const uint64_t headPage = roFirstFullPage + (uint64_t{firstBi} << 16u);
                            const auto headPgState = roGuard.QueryPageState(headPage);
                            if (headPgState.faultCooldownActive ||
                                (headPgState.backedOff && !headPgState.backoffCooldownElapsed)) {
                                ++ri;
                                continue;
                            }
                            size_t runLen = 1u;
                            while (ri + runLen < readyToArm.size() &&
                                   runLen < kArmBatchMax &&
                                   readyToArm[ri + runLen] == firstBi + static_cast<UINT>(runLen)) {
                                ++runLen;
                            }
                            bool batchHandled = false;
                            if (runLen >= 2u) {
                                uint64_t batchEpoch = 0ull;
                                bool sawPrivate = false;
                                size_t skipUnarmable = 0u;
                                size_t armedRun = roGuard.TryArmContiguousXmemSingleAliasRun(
                                    headPage, runLen,
                                    std::span<ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof>(
                                        armProofs.data(), runLen),
                                    batchEpoch, &sawPrivate, &skipUnarmable);
                                if (armedRun >= 2u) {
                                    --armBudget;
                                    for (size_t k = 0u; k < armedRun; ++k) {
                                        const auto& xp = armProofs[k];
                                        if (xp.primaryPage >= 0x10000ull) {
                                            auto& dst = heap->mirrorRoBlocks_[firstBi + static_cast<UINT>(k)];
                                            dst.primaryPage = xp.primaryPage;
                                            dst.peerPage = xp.peerPage;
                                            dst.aliasSetHash = xp.aliasSetHash;
                                            dst.physicalId = xp.physicalId;
                                            dst.sectionMapEpoch = xp.sectionMapEpoch;
                                            dst.observedGlobalMapGen = xp.observedGlobalMapGen;
                                            dst.roEpoch = batchEpoch;
                                            dst.privateAllocBase = 0ull;
                                            dst.pfnSlot = xp.pfnSlot;
                                            dst.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                                            dst.armed = 1u;
                                            dst.ClearSecEpoch();
                                            anyArmStateChanged = true;
                                            try { newlyArmedBlocks.push_back(firstBi + static_cast<UINT>(k)); } catch (...) {}
                                        }
                                    }
                                    ri += armedRun;
                                    batchHandled = true;
                                } else if (skipUnarmable > 0u) {
                                    --armBudget;
                                    const size_t skipN = (std::min)(skipUnarmable, runLen);
                                    for (size_t k = 0u; k < skipN; ++k) {
                                        auto& sb = heap->mirrorRoBlocks_[firstBi + static_cast<UINT>(k)];
                                        sb.unarmable = 1u;
                                        sb.quietStreak = 0u;
                                    }
                                    ri += skipN;
                                    batchHandled = true;
                                } else if (sawPrivate) {
                                    uint64_t privBase = 0ull;
                                    armedRun = roGuard.TryArmContiguousPrivateRun(
                                        headPage, runLen, privBase, batchEpoch);
                                    if (armedRun >= 2u && privBase != 0ull) {
                                        --armBudget;
                                        for (size_t k = 0u; k < armedRun; ++k) {
                                            auto& dst = heap->mirrorRoBlocks_[firstBi + static_cast<UINT>(k)];
                                            dst.primaryPage = headPage + (uint64_t{k} << 16u);
                                            dst.peerPage = 0ull;
                                            dst.aliasSetHash = 0ull;
                                            dst.physicalId = 0ull;
                                            dst.sectionMapEpoch = 0ull;
                                            dst.observedGlobalMapGen = 0ull;
                                            dst.roEpoch = batchEpoch;
                                            dst.privateAllocBase = privBase;
                                            dst.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                                            dst.aliasCount = 1u;
                                            dst.armed = 2u;
                                            dst.ClearSecEpoch();
                                            anyArmStateChanged = true;
                                            try { newlyArmedBlocks.push_back(firstBi + static_cast<UINT>(k)); } catch (...) {}
                                        }
                                        ri += armedRun;
                                        batchHandled = true;
                                    }
                                }
                            }
                            if (!batchHandled) {
                                --armBudget;
                                auto& dst = heap->mirrorRoBlocks_[firstBi];
                                ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof xp{};
                                uint64_t armedEp = 0ull;
                                ScarlettReadOnlyPageGuard::XmemArmStatus xStatus =
                                    ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
                                if (roGuard.TryArmXmemMappedPage(headPage, xp, armedEp, &xStatus)) {
                                    dst.primaryPage = xp.primaryPage;
                                    dst.peerPage = xp.peerPage;
                                    dst.aliasSetHash = xp.aliasSetHash;
                                    dst.physicalId = xp.physicalId;
                                    dst.sectionMapEpoch = xp.sectionMapEpoch;
                                    dst.observedGlobalMapGen = xp.observedGlobalMapGen;
                                    dst.roEpoch = armedEp;
                                    dst.privateAllocBase = 0ull;
                                    dst.pfnSlot = xp.pfnSlot;
                                    dst.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                                    dst.armed = 1u;
                                    dst.ClearSecEpoch();
                                    anyArmStateChanged = true;
                                    try { newlyArmedBlocks.push_back(firstBi); } catch (...) {}
                                } else if (xStatus == ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
                                    const uint64_t privBase =
                                        ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(headPage);
                                    if (privBase != 0ull &&
                                        roGuard.TryArmPage(
                                            headPage, 0ull,
                                            ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEp)) {
                                        dst.primaryPage = headPage;
                                        dst.peerPage = 0ull;
                                        dst.aliasSetHash = 0ull;
                                        dst.physicalId = 0ull;
                                        dst.sectionMapEpoch = 0ull;
                                        dst.observedGlobalMapGen = 0ull;
                                        dst.roEpoch = armedEp;
                                        dst.privateAllocBase = privBase;
                                        dst.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                                        dst.aliasCount = 1u;
                                        dst.armed = 2u;
                                        dst.ClearSecEpoch();
                                        anyArmStateChanged = true;
                                        try { newlyArmedBlocks.push_back(firstBi); } catch (...) {}
                                    } else {
                                        dst.unarmable = 1u;
                                        dst.quietStreak = 0u;
                                    }
                                } else if (xStatus == ScarlettReadOnlyPageGuard::XmemArmStatus::CooldownOrBackedOff) {
                                    dst.quietStreak = 0u;
                                } else {
                                    dst.unarmable = 1u;
                                    dst.quietStreak = 0u;
                                }
                                ++ri;
                            }
                        }

                        // Post-arm linearizability check: verify no CPU write slipped in
                        // between the pre-arm hash check and VirtualProtect(PAGE_READONLY).
                        for (UINT armedBi : newlyArmedBlocks) {
                            auto& blk = heap->mirrorRoBlocks_[armedBi];
                            if (blk.armed == 0u) {
                                continue;
                            }
                            const UINT blkFirst4k = (roFirstSlot >> 7u) + (armedBi << 4u);
                            bool blkHasFail = false;
                            bool blkHasDef = false;
                            uint64_t postH0s[16]{};
                            uint64_t postH1s[16]{};
#if defined(_M_X64) || defined(__x86_64__)
                            if (s_mirrorHasAvx2) {
                                const uint8_t* const blkPtr = basePtr + SIZE_T{blkFirst4k} * 4096u;
                                for (UINT sp = 0u; sp < 16u; ++sp) {
                                    hashRollingPage4kAvx2Body(blkPtr + SIZE_T{sp} * 4096u, blkFirst4k + sp, postH0s[sp], postH1s[sp]);
                                }
                                _mm256_zeroupper();
                            } else
#endif
                            {
                                for (UINT sp = 0u; sp < 16u; ++sp) {
                                    hashRollingPage128(blkFirst4k + sp, postH0s[sp], postH1s[sp]);
                                }
                            }
                            for (UINT sp = 0u; sp < 16u; ++sp) {
                                const UINT pIdx = blkFirst4k + sp;
                                const uint64_t postH0 = postH0s[sp];
                                const uint64_t postH1 = postH1s[sp];
                                const uint64_t prev0 =
                                    rollingHashes[size_t{pIdx} * 2u + 0u].load(std::memory_order_acquire);
                                const uint64_t prev1 =
                                    rollingHashes[size_t{pIdx} * 2u + 1u].load(std::memory_order_acquire);
                                if (prev0 != postH0 || (prev1 & ~3ull) != postH1) {
                                    const bool postOk = processAlignedPageSlots(pIdx, postH0, postH1);
                                    if (!postOk) {
                                        roScanOk = false;
                                    }
                                    if (!postOk || !curPageClean) {
                                        blk.armed = 0u;
                                        blk.quietStreak = 0u;
                                        blk.ClearSecEpoch();
                                        anyArmStateChanged = true;
                                        break;
                                    }
                                    blkHasFail |= curPageHasFailed;
                                    blkHasDef |= curPageHasDeferredPend;
                                } else {
                                    blkHasFail |= ((prev1 & 1ull) != 0ull);
                                    blkHasDef |= ((prev1 & 2ull) != 0ull);
                                }
                            }
                            if (blk.armed != 0u) {
                                blk.hasFailedSubPage = blkHasFail ? 1u : 0u;
                                blk.hasDeferredSubPage = blkHasDef ? 1u : 0u;
                                const bool stillCleanAfterPost = (blk.armed == 2u)
                                    ? roGuard.IsPrivatePageStillClean(
                                          blk.primaryPage, blk.privateAllocBase, blk.roEpoch)
                                    : (roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                                       (blk.peerPage == 0ull ||
                                        roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch)));
                                if (!stillCleanAfterPost) {
                                    blk.armed = 0u;
                                    blk.quietStreak = 0u;
                                    blk.ClearSecEpoch();
                                    anyArmStateChanged = true;
                                }
                            }
                        }
                        // Batch inline section-epoch capture over contiguous runs of cold newly armed
                        // XMem blocks instead of querying XMem per 64 KiB block.
                        for (size_t ni = 0u; ni < newlyArmedBlocks.size(); ) {
                            const UINT headBi = newlyArmedBlocks[ni];
                            auto& headBlk = heap->mirrorRoBlocks_[headBi];
                            if (headBlk.armed != 1u || headBlk.faultBackoff != 0u ||
                                headBlk.secEpochSlotId != 0u || headBlk.secEpochQueryFailed != 0u ||
                                headBlk.observedGlobalMapGen == 0ull) {
                                ++ni;
                                continue;
                            }
                            const uint64_t runStart = headBlk.primaryPage;
                            const uint64_t runGen = headBlk.observedGlobalMapGen;
                            size_t runLen = 1u;
                            while (ni + runLen < newlyArmedBlocks.size()) {
                                const UINT nextBi = newlyArmedBlocks[ni + runLen];
                                if (nextBi != headBi + static_cast<UINT>(runLen)) break;
                                const auto& nb = heap->mirrorRoBlocks_[nextBi];
                                if (nb.armed != 1u || nb.faultBackoff != 0u ||
                                    nb.secEpochSlotId != 0u || nb.secEpochQueryFailed != 0u ||
                                    nb.observedGlobalMapGen != runGen ||
                                    nb.primaryPage != runStart + (uint64_t{runLen} << 16u)) {
                                    break;
                                }
                                ++runLen;
                            }
                            MirrorXMemSectionRangeEpoch runTok{};
                            if (QueryMirrorXMemSectionRangeEpoch(runStart, uint64_t{runLen} << 16u, runTok) &&
                                runTok.chunkCount >= 1u && runTok.mappingGen == runGen) {
                                for (size_t k = 0u; k < runLen; ++k) {
                                    StoreRoBlockInlineSecEpoch(heap->mirrorRoBlocks_[headBi + static_cast<UINT>(k)], runTok);
                                }
                            } else {
                                for (size_t k = 0u; k < runLen; ++k) {
                                    heap->mirrorRoBlocks_[headBi + static_cast<UINT>(k)].secEpochQueryFailed = 1u;
                                }
                            }
                            ni += runLen;
                        }
                    }

                    if (anyArmStateChanged || anyArmedTagChanged || !heap->mirrorRoSummaryValid_) {
                        rebuildMirrorRoSummary(/*publishProofs=*/anyArmStateChanged);
                    }
                    if (roScanOk) {
                        heap->mirrorRoLastFaultSeq_ = (std::max)(preLoopFaultSeq, obsFaultSeq);
                        heap->mirrorRoCheckedGlobalClearEpoch_ = curGlobalClearEpoch;
                        if (anySigCleared) {
                            heap->mirrorRoObservedSigClearEpoch_ = curSigClearEpoch;
                        }
                    }
                    secondHalfOk = roScanOk;
                } else {
                    const bool firstHalfOk = scanRange(startCursor, scanSlots);
                    secondHalfOk = firstHalfOk && (startCursor == 0u || scanRange(0u, startCursor));
                }
            } else {
                const bool firstHalfOk = scanRange(startCursor, scanSlots);
                secondHalfOk = firstHalfOk && (startCursor == 0u || scanRange(0u, startCursor));
            }
            if (mirrorProfOn) {
                if (mirrorPagesScannedLocal) {
                    cpuMirrorStats_.xrayMirrorPagesScanned.fetch_add(mirrorPagesScannedLocal, std::memory_order_relaxed);
                }
                if (mirrorPagesSkippedLocal) {
                    cpuMirrorStats_.xrayMirrorPagesHashSkipped.fetch_add(mirrorPagesSkippedLocal, std::memory_order_relaxed);
                }
            }
            if (secondHalfOk) {
                const LONGLONG retryDoneQpc = (topoRetryDue || streamRetryDue) ? QpcNow() : 0LL;
                if (topoRetryDue) {
                    heap->lastFailedRetryEpoch_.store(curTopoEpoch, std::memory_order_release);
                    heap->lastFailedRetryGlobalClearEpoch_.store(curGlobalClearForRetry, std::memory_order_release);
                    heap->lastTopoFailedRetryQpc_.store(retryDoneQpc, std::memory_order_relaxed);
                }
                if (streamRetryDue) {
                    heap->lastStreamFailedRetryEpoch_.store(curStreamRetryEpoch, std::memory_order_release);
                    heap->lastStreamFailedRetryQpc_.store(retryDoneQpc, std::memory_order_relaxed);
                }
            }
            if (allowDeferredUmaTex) {
                heap->bindlessSyncCursor_.store(
                    hasDeferredNextCursor ? (nextCursor % scanSlots) : 0u, std::memory_order_relaxed);
            }
        }
        if (mirrorProfOn) mirrorScanTicksLocal += (QpcNow() - scanProfT0);
    }
    const LONGLONG sampProfT0 = mirrorProfOn ? QpcNow() : 0LL;
    const auto& samplerHeaps = heapsByType_[static_cast<size_t>(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)];
    for (Heap* heap : samplerHeaps) {
        if (skipAllHeapScans) break;
        if (!heap || !heap->visible_ || !heap->mirrorXboxCpu_) continue;
        if (!isHeapTouched(heap)) {
            cpuMirrorStats_.touchedHeapSyncSkips.fetch_add(1ull, std::memory_order_relaxed);
            continue;
        }
        const UINT directSlots = heap->DirectVisibleCount();
        const UINT slotStride = heap->cpuRanges_[0].increment;
        const UINT64 baseAddr = heap->cpuRanges_[0].base;
        if (directSlots == 0u || slotStride < sizeof(SamplerMirrorToken) || baseAddr == 0ull) continue;
        const UINT64 directBytes64 = UINT64{directSlots} * slotStride;
        UINT syncedSamplers = 0u;
        const bool useWatch = hasFn != nullptr && queryFn != nullptr &&
            directBytes64 <= (std::numeric_limits<SIZE_T>::max)() &&
            hasFn(reinterpret_cast<LPCVOID>(static_cast<SIZE_T>(baseAddr)),
                  static_cast<SIZE_T>(directBytes64)) != FALSE;
        if (useWatch || heap->mirrorWatchNeedsRescan_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> watchLock(heap->mirrorWatchMutex_);
            bool complete = useWatch && !heap->mirrorWatchNeedsRescan_.load(std::memory_order_relaxed) &&
                VisitResetDescriptorPages(queryFn, static_cast<uintptr_t>(baseAddr),
                    static_cast<SIZE_T>(directBytes64), slotStride, directSlots, [&](UINT begin, UINT end) {
                        bool pageComplete = false;
                        syncedSamplers += SyncDirectMirroredSamplerRange(*heap, begin, end - begin, &pageComplete);
                        return pageComplete;
                    });
            if (!complete) {
                syncedSamplers += SyncDirectMirroredSamplerRange(*heap, 0u, directSlots, &complete);
            }
            heap->mirrorWatchNeedsRescan_.store(!complete, std::memory_order_release);
        } else {
            // If this sampler heap is 64 KiB aligned & >= 64 KiB, use RO-guard so cold
            // sampler pages skip even the full-heap hash in O(1) after 2 quiet submits.
            constexpr uint64_t kSamplerRoPageBytes = 65536ull;
            const bool samplerRoEligible =
                heap->mirrorRangeValidated_ &&
                (baseAddr & (kSamplerRoPageBytes - 1ull)) == 0ull &&
                directBytes64 >= kSamplerRoPageBytes &&
                (directBytes64 & (kSamplerRoPageBytes - 1ull)) == 0ull &&
                ScarlettReadOnlyPageGuard::IsEnabled();
            bool samplerSkippedByRo = false;
            bool samplerScannedByRo = false;
            if (samplerRoEligible) {
                const UINT sBlockCount = static_cast<UINT>(directBytes64 >> 16u);
                const uint64_t curSamplerXmemGen = mapped_identity::MappingGeneration();
                auto& roGuard = ScarlettReadOnlyPageGuard::SharedInstance();
                std::lock_guard<std::mutex> roLock(heap->mirrorRoMutex_);
                if (heap->mirrorRoBlocks_.size() != sBlockCount ||
                    heap->mirrorRoBasePage_ != baseAddr) {
                    heap->DisarmMirrorRoGuardLocked();
                    try {
                        heap->mirrorRoBlocks_.assign(sBlockCount, Heap::MirrorRoBlockState{});
                        heap->mirrorRoBasePage_ = baseAddr;
                        heap->mirrorRoLastFaultSeq_ = roGuard.CurrentFaultLogSeq();
                        heap->mirrorRoVerifiedXmemGen_ = curSamplerXmemGen;
                    } catch (...) {
                        heap->DisarmMirrorRoGuardLocked();
                    }
                }
                if (heap->mirrorRoBlocks_.size() == sBlockCount) {
                    samplerScannedByRo = true;
                    const uint64_t curSigClear =
                        heap->mirrorRoSigClearEpoch_.load(std::memory_order_acquire);
                    const bool sigCleared = (curSigClear != heap->mirrorRoObservedSigClearEpoch_);
                    const uint64_t preSeq = roGuard.CurrentFaultLogSeq();
                    uint64_t obsSeq = heap->mirrorRoLastFaultSeq_;
                    const bool allArmed = (heap->mirrorRoArmedCount_ == sBlockCount && sBlockCount > 0u);
                    bool allClean = false;
                    if (allArmed && !sigCleared && heap->mirrorRoFirstArmedPage_ != 0ull) {
                        bool noFault = !roGuard.HasFaultOverlapRangesSince(
                            heap->mirrorRoLastFaultSeq_,
                            heap->mirrorRoFirstArmedPage_, heap->mirrorRoLastArmedPage_,
                            heap->mirrorRoPeerFirstPage_, heap->mirrorRoPeerLastPage_,
                            &obsSeq);
                        if (noFault && curSamplerXmemGen != 0ull &&
                            heap->mirrorRoVerifiedXmemGen_ < curSamplerXmemGen) {
                            for (auto& blk : heap->mirrorRoBlocks_) {
                                if (blk.armed != 1u || blk.physicalId == 0ull) continue;
                                uint64_t obsGen = blk.observedGlobalMapGen;
                                const bool ok = roGuard.IsXmemMappedPageStillClean(
                                    blk.primaryPage, blk.pfnSlot, blk.roEpoch,
                                    blk.physicalId, blk.sectionMapEpoch,
                                    static_cast<uint32_t>(blk.aliasCount), blk.aliasSetHash, obsGen);
                                if (ok) {
                                    if (obsGen > blk.observedGlobalMapGen) blk.observedGlobalMapGen = obsGen;
                                } else {
                                    blk.armed = 0u;
                                    blk.quietStreak = 0u;
                                    noFault = false;
                                }
                            }
                            if (noFault) heap->mirrorRoVerifiedXmemGen_ = curSamplerXmemGen;
                        }
                        if (noFault) {
                            if (obsSeq > heap->mirrorRoLastFaultSeq_) {
                                heap->mirrorRoLastFaultSeq_ = obsSeq;
                            }
                            allClean = true;
                        }
                    }
                    if (allClean) {
                        samplerSkippedByRo = true;
                    } else {
                        const uint64_t prevHash0 = heap->samplerMirrorHash0_.load(std::memory_order_acquire);
                        const uint64_t prevHash1 = heap->samplerMirrorHash1_.load(std::memory_order_acquire);
                        syncedSamplers = SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
                        const uint64_t afterHash0 = heap->samplerMirrorHash0_.load(std::memory_order_acquire);
                        const uint64_t afterHash1 = heap->samplerMirrorHash1_.load(std::memory_order_acquire);
                        const bool samplerMutated =
                            (syncedSamplers > 0u) || (prevHash0 != afterHash0) || (prevHash1 != afterHash1);
                        uint64_t armedCnt = 0ull;
                        uint64_t minPrim = UINT64_MAX, maxPrim = 0ull;
                        uint64_t minPeer = UINT64_MAX, maxPeer = 0ull;
                        for (UINT bi = 0u; bi < sBlockCount; ++bi) {
                            auto& blk = heap->mirrorRoBlocks_[bi];
                            if (blk.armed != 0u) {
                                const bool stillOk = (blk.armed == 2u)
                                    ? roGuard.IsPrivatePageStillClean(
                                          blk.primaryPage, blk.privateAllocBase, blk.roEpoch)
                                    : (roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch) &&
                                       (blk.peerPage == 0ull ||
                                        roGuard.IsPageStillClean(blk.peerPage, blk.pfnSlot, blk.roEpoch)));
                                if (!stillOk) {
                                    blk.armed = 0u;
                                    blk.quietStreak = 0u;
                                    if (blk.faultBackoff < 4u) ++blk.faultBackoff;
                                }
                            }
                            if (blk.armed == 0u) {
                                if (samplerMutated || afterHash0 == 0ull) {
                                    blk.quietStreak = 0u;
                                } else {
                                    if (blk.quietStreak < 64u) ++blk.quietStreak;
                                    const uint8_t reqQuiet = (blk.faultBackoff == 0u)
                                        ? uint8_t{2u}
                                        : static_cast<uint8_t>((std::min<uint32_t>)(
                                              32u, 4u << static_cast<uint32_t>(blk.faultBackoff - 1u)));
                                    if (blk.unarmable == 0u && blk.quietStreak >= reqQuiet) {
                                        const uint64_t pageVa = baseAddr + (uint64_t{bi} << 16u);
                                        ScarlettReadOnlyPageGuard::XmemMappedPageGuardProof xp{};
                                        uint64_t armedEp = 0ull;
                                        ScarlettReadOnlyPageGuard::XmemArmStatus xSt =
                                            ScarlettReadOnlyPageGuard::XmemArmStatus::Failed;
                                        if (roGuard.TryArmXmemMappedPage(pageVa, xp, armedEp, &xSt)) {
                                            blk.primaryPage = xp.primaryPage;
                                            blk.peerPage = xp.peerPage;
                                            blk.aliasSetHash = xp.aliasSetHash;
                                            blk.physicalId = xp.physicalId;
                                            blk.sectionMapEpoch = xp.sectionMapEpoch;
                                            blk.observedGlobalMapGen = xp.observedGlobalMapGen;
                                            blk.roEpoch = armedEp;
                                            blk.pfnSlot = xp.pfnSlot;
                                            blk.aliasCount = static_cast<uint8_t>(xp.writableAliasCount);
                                            blk.armed = 1u;
                                        } else if (xSt == ScarlettReadOnlyPageGuard::XmemArmStatus::NotXmemMapped) {
                                            const uint64_t privBase =
                                                ScarlettReadOnlyPageGuard::QueryPrivateWritableAllocationBase(pageVa);
                                            if (privBase != 0ull &&
                                                roGuard.TryArmPage(
                                                    pageVa, 0ull,
                                                    ScarlettReadOnlyPageGuard::kUnknownPfnSlot, armedEp)) {
                                                blk.primaryPage = pageVa;
                                                blk.peerPage = 0ull;
                                                blk.roEpoch = armedEp;
                                                blk.privateAllocBase = privBase;
                                                blk.pfnSlot = ScarlettReadOnlyPageGuard::kUnknownPfnSlot;
                                                blk.aliasCount = 1u;
                                                blk.armed = 2u;
                                            } else {
                                                blk.unarmable = 1u;
                                            }
                                        } else if (xSt != ScarlettReadOnlyPageGuard::XmemArmStatus::CooldownOrBackedOff) {
                                            blk.unarmable = 1u;
                                        }
                                        if (blk.armed != 0u) {
                                            // Post-arm linearizability check for sampler page.
                                            syncedSamplers += SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
                                            if (!roGuard.IsPageStillClean(blk.primaryPage, blk.pfnSlot, blk.roEpoch)) {
                                                blk.armed = 0u;
                                                blk.quietStreak = 0u;
                                            }
                                        }
                                    }
                                }
                            }
                            if (blk.armed != 0u) {
                                ++armedCnt;
                                if (blk.primaryPage < minPrim) minPrim = blk.primaryPage;
                                if (blk.primaryPage > maxPrim) maxPrim = blk.primaryPage;
                                if (blk.peerPage >= 0x10000ull) {
                                    if (blk.peerPage < minPeer) minPeer = blk.peerPage;
                                    if (blk.peerPage > maxPeer) maxPeer = blk.peerPage;
                                }
                            }
                        }
                        heap->mirrorRoArmedCount_ = armedCnt;
                        heap->mirrorRoFirstArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? minPrim : 0ull;
                        heap->mirrorRoLastArmedPage_ = (armedCnt != 0ull && maxPrim != 0ull) ? maxPrim : 0ull;
                        heap->mirrorRoPeerFirstPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? minPeer : 0ull;
                        heap->mirrorRoPeerLastPage_ = (armedCnt != 0ull && maxPeer != 0ull) ? maxPeer : 0ull;
                        heap->mirrorRoLastFaultSeq_ = (std::max)(preSeq, obsSeq);
                        heap->mirrorRoObservedSigClearEpoch_ = curSigClear;
                        if (curSamplerXmemGen != 0ull) {
                            heap->mirrorRoVerifiedXmemGen_ = curSamplerXmemGen;
                        }
                    }
                }
            }
            if (!samplerSkippedByRo && !samplerScannedByRo) {
                syncedSamplers = SyncDirectMirroredSamplerRange(*heap, 0u, directSlots);
            }
        }
        if (syncedSamplers > 0u) {
            totalSynced += syncedSamplers;
            cpuMirrorStats_.bindlessSlots.fetch_add(syncedSamplers, std::memory_order_relaxed);
        }
    }
    if (mirrorProfOn) {
        mirrorSampTicksLocal += (QpcNow() - sampProfT0);
    }
    // Decoupled background texture upgrade queue (P0-R4): advances deferred UMA
    // texture upgrades and no-access promotions strictly from queued per-heap
    // bitsets without scanning raw mirror memory on untouched heaps.
    totalSynced += DrainBackgroundTextureUpgradesLocked(
        allowDeferredUmaTex && options.drainBackgroundTextureUpgrades,
        mirrorProfOn ? &mirrorDefDrainTicksLocal : nullptr);
    if (mirrorProfOn) {
        if (mirrorCbvTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorCbvTicks.fetch_add(
                static_cast<UINT64>(mirrorCbvTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorRebindTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorRebindTicks.fetch_add(
                static_cast<UINT64>(mirrorRebindTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorPendTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorPendTicks.fetch_add(
                static_cast<UINT64>(mirrorPendTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorDefDrainTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorDefDrainTicks.fetch_add(
                static_cast<UINT64>(mirrorDefDrainTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorScanTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorScanTicks.fetch_add(
                static_cast<UINT64>(mirrorScanTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorSampTicksLocal > 0LL) {
            cpuMirrorStats_.xrayMirrorSampTicks.fetch_add(
                static_cast<UINT64>(mirrorSampTicksLocal), std::memory_order_relaxed);
        }
        if (mirrorRoBlocksSkippedLocal > 0ull) {
            cpuMirrorStats_.xrayMirrorRoBlocksSkipped.fetch_add(
                mirrorRoBlocksSkippedLocal, std::memory_order_relaxed);
        }
        if (mirrorRoBlocksVisitedLocal > 0ull) {
            cpuMirrorStats_.xrayMirrorRoBlocksVisited.fetch_add(
                mirrorRoBlocksVisitedLocal, std::memory_order_relaxed);
        }
    }
    cpuMirrorStats_.writeWatchActive.store(activeWatchHeaps, std::memory_order_relaxed);
    return totalSynced;
}

} // namespace pc_compat
