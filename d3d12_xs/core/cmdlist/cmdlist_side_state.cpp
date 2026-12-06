// Per-command-list side-state registry, GPU active-time query pool,
// pending-barrier queue, staging pools, and UMA/readback copy helpers.

#include "cmdlist_core_internal.h"
#include "../queue_state/queue_execution_metrics.h"
#include "../uma/uma_budget_trim.h"
#include "../uma/uma_buffer_refresh.h"
#include "../../memory/scarlett_mapped_identity.h"
#include "../../memory/scarlett_memory_domains.h"
#include "../../../xmem/xmem_region_metadata.h"
#include "../../memory/scarlett_resource_pool_core.h"
#include "../../memory/scarlett_translated_page_directory.h"
#include "../../memory/scarlett_upload_policy.h"
#include "../../memory/scarlett_writable_buffer_publication.h"
#include "../../memory/scarlett_writable_buffer_tiles.h"
#include "../../scarlett_gpu_written_tracker.h"
#include "../../scarlett_native_transfers.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal {

using namespace cmdlist_telemetry;
using namespace cmdlist_support;
using namespace cmdlist_core_detail;

namespace {

SRWLOCK g_cmdListGpuActivePoolLock = SRWLOCK_INIT;
// Cache identity without keeping the native device alive forever.
std::vector<std::weak_ptr<CmdListGpuActivePool>> g_cmdListGpuActivePools;

std::atomic<uint64_t> g_sideStateDestroyEpoch{1ull};

struct SideStateShard {
    using MapType = std::unordered_map<const ScarlettCommandList*, std::unique_ptr<CommandListCoreSideState>>;
    SRWLOCK lock = SRWLOCK_INIT;
    MapType map;
    static constexpr size_t kBodyBytes = sizeof(SRWLOCK) + sizeof(MapType);
    static constexpr size_t kPadBytes = (64u - (kBodyBytes % 64u)) % 64u;
    std::byte pad_[kPadBytes ? kPadBytes : 64u]{};
};
static_assert((sizeof(SideStateShard) % 64u) == 0u);

constexpr size_t kSideStateShardCount = 64u;

SideStateShard& GetSideStateShard(const ScarlettCommandList* list) noexcept
{
    alignas(64) static std::array<SideStateShard, kSideStateShardCount> s_shards{};
    const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
    const size_t idx = static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    return s_shards[idx];
}

struct SideStateTlsCache {
    static constexpr size_t kSlots = 64u;
    struct Entry {
        const ScarlettCommandList* key = nullptr;
        CommandListCoreSideState* state = nullptr;
        uint64_t epoch = 0ull;
    };
    const ScarlettCommandList* lastKey = nullptr;
    CommandListCoreSideState* lastState = nullptr;
    uint64_t lastEpoch = 0ull;
    std::array<Entry, kSlots> entries{};

    static size_t SlotIndex(const ScarlettCommandList* list) noexcept
    {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(list);
        return static_cast<size_t>((bits * 11400714819323198485ull) >> 58u);
    }

    inline CommandListCoreSideState* Lookup(const ScarlettCommandList* list, uint64_t curEpoch) noexcept
    {
        if (lastKey == list && lastEpoch == curEpoch) {
            return lastState;
        }
        const Entry& slot = entries[SlotIndex(list)];
        if (slot.key == list && slot.epoch == curEpoch) {
            lastKey = list;
            lastState = slot.state;
            lastEpoch = curEpoch;
            return slot.state;
        }
        return nullptr;
    }

    inline void Insert(const ScarlettCommandList* list, CommandListCoreSideState* state, uint64_t curEpoch) noexcept
    {
        entries[SlotIndex(list)] = Entry{list, state, curEpoch};
        lastKey = list;
        lastState = state;
        lastEpoch = curEpoch;
    }
};

SideStateTlsCache& GetSideStateTls() noexcept
{
    thread_local SideStateTlsCache tlCache{};
    return tlCache;
}

bool BarrierTouchesResource(const D3D12_RESOURCE_BARRIER& b, ID3D12Resource* res) noexcept
{
    switch (b.Type) {
    case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
        return b.Transition.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_UAV:
        return b.UAV.pResource == nullptr || b.UAV.pResource == res;
    case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
        return b.Aliasing.pResourceBefore == nullptr || b.Aliasing.pResourceAfter == nullptr ||
               b.Aliasing.pResourceBefore == res || b.Aliasing.pResourceAfter == res;
    default:
        return true;
    }
}

void AppendPendingBarrierUnchecked(CommandListCoreSideState& side, const D3D12_RESOURCE_BARRIER& barrier) noexcept
{
    if (!side.pendingRegistered) {
        side.pendingRegistered = true;
        g_listsWithPendingBarriers.fetch_add(1u, std::memory_order_relaxed);
    }
    side.pendingBarriers[side.pendingBarrierCount++] = barrier;
}

constexpr uint32_t kValidDesktopDirectResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDEX_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RENDER_TARGET) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_DEPTH_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_STREAM_OUT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RESOLVE_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);

constexpr uint32_t kValidDesktopVideoResourceStateMask =
    kValidDesktopDirectResourceStateMask |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_DECODE_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_READ) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VIDEO_ENCODE_WRITE);

constexpr uint32_t kValidDesktopComputeResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

constexpr uint32_t kValidDesktopCopyResourceStateMask =
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_DEST) |
    static_cast<uint32_t>(D3D12_RESOURCE_STATE_COPY_SOURCE);

bool IsOriginalProtectWritableOrUnrestricted(DWORD originalProtect) noexcept
{
    const DWORD baseProt = originalProtect & 0xFFu;
    if (baseProt == 0u) {
        return true;
    }
    return baseProt == PAGE_READWRITE ||
           baseProt == PAGE_WRITECOPY ||
           baseProt == PAGE_EXECUTE_READWRITE ||
           baseProt == PAGE_EXECUTE_WRITECOPY;
}

struct FastXMemReadbackProbe {
    pc_compat::ScarlettXMemSemantics sem{};
    pc_compat::ScarlettPhysicalMappingCategory mappingCategory =
        pc_compat::ScarlettPhysicalMappingCategory::Unknown;
    bool hasMetadata = false;
    bool coversFullRange = false;
    bool fullRangeGpuWritable = false;
    bool confirmedCommittedWritable = false;
    bool protAllowsWrite = false;
    bool isDemandCommit = false;
    bool singlePage4k = false;
    bool isPrivateCommitted = false;
    bool isNonStreamingCategory = false;
    bool gpuOptimalFromReservation = false;
};

// Fast single-call XMem metadata lookup for readback eligibility/accessibility.
// Avoids QueryScarlettXMemRegionMetadata's per-64KiB VirtualQuery + physical-identity loop.
FastXMemReadbackProbe ProbeFastXMemRegionForReadback(UINT64 address, UINT64 bytes) noexcept
{
    FastXMemReadbackProbe out{};
    if (address < 0x10000ull || bytes == 0ull || bytes > UINT64_MAX - address) {
        return out;
    }
    static std::atomic<PfnXMemCompatQueryRegionMetadata> s_cachedQuery{nullptr};
    PfnXMemCompatQueryRegionMetadata query = s_cachedQuery.load(std::memory_order_acquire);
    if (!query) {
        if (const HMODULE mod = GetModuleHandleW(L"xmem.dll")) {
            query = reinterpret_cast<PfnXMemCompatQueryRegionMetadata>(
                GetProcAddress(mod, "XMemCompatQueryRegionMetadata"));
            if (query) {
                s_cachedQuery.store(query, std::memory_order_release);
            }
        }
    }
    if (!query) {
        return out;
    }
    XMEM_COMPAT_REGION_METADATA first{};
    if (!query(address, &first)) {
        return out;
    }
    const auto category = pc_compat::ConvertXMemCompatMappingCategory(first.mappingCategory);
    pc_compat::ScarlettXMemRegionMetadata meta{};
    meta.hasXMemFlags = first.xmemFlags != 0ull;
    meta.xmemFlags = first.xmemFlags;
    meta.hasPhysicalFlags = first.physicalFlags != 0ull;
    meta.physicalFlags = first.physicalFlags;
    meta.hasOriginalProtect = first.originalProtect != 0u;
    meta.originalProtect = first.originalProtect;
    meta.hasMemoryType = first.memoryType != XMEM_COMPAT_MEMORY_TYPE_NONE;
    meta.memoryType = static_cast<pc_compat::ScarlettXAllocMemoryType>(first.memoryType);
    meta.regionFlags = first.flags;
    meta.mappingCategory = category;
    out.sem = pc_compat::DecodeScarlettXMemSemantics(meta);
    out.mappingCategory = category;
    out.hasMetadata = true;
    out.isPrivateCommitted =
        (category == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted);
    out.isNonStreamingCategory =
        out.isPrivateCommitted ||
        (category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection);
    out.gpuOptimalFromReservation =
        (first.xmemFlags != 0ull) || (first.memoryType != XMEM_COMPAT_MEMORY_TYPE_NONE);

    const bool coversFullRange =
        first.regionBase <= address &&
        first.regionSize > (address - first.regionBase) &&
        bytes <= (first.regionSize - (address - first.regionBase));
    out.coversFullRange = coversFullRange;
    const bool liveCommitted =
        (first.flags & XMEM_COMPAT_REGION_FLAG_COMMITTED) != 0u &&
        (first.flags & XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP) == 0u;
    const bool validCategory =
        category == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted ||
        category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
        category == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
        category == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
    const bool isPhysicalDirectMap =
        category == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
        category == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
        category == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
    constexpr DWORD kGpuRoOrExecMask = 0x00001000u | 0x00004000u | 0x00008000u;
    constexpr DWORD kGpuRwMask = 0x00002000u | 0x00010000u;
    const bool explicitGpuRoOrExec =
        ((first.originalProtect & kGpuRoOrExecMask) != 0u) &&
        ((first.originalProtect & kGpuRwMask) == 0u);
    const bool gpuWritable =
        !explicitGpuRoOrExec &&
        !(out.sem.gpuReadOnlyKnown && !out.sem.gpuWriteAllowedKnown) &&
        !out.sem.gpuNoAccessKnown;
    out.fullRangeGpuWritable = coversFullRange && gpuWritable;
    // Managed placeholder pools store the placeholder's PAGE_NOACCESS in originalProtect
    // even when a live committed directMap is mapped PAGE_READWRITE; only reject explicit
    // CPU read-only protections on physical direct maps.
    const bool protAllowsWrite =
        IsOriginalProtectWritableOrUnrestricted(first.originalProtect) ||
        (isPhysicalDirectMap && ((first.originalProtect & 0xFFu) == PAGE_NOACCESS));
    // Demand-commit sections only check the first page in XMemCompatQueryRegionMetadata;
    // multi-page spans verify all pages on first slow-path capture and cache the template.
    const bool isDemandCommit =
        (first.flags & XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT) != 0u;
    const bool singlePage4k =
        ((address >> 12u) == ((address + (bytes - 1ull)) >> 12u));
    out.protAllowsWrite = protAllowsWrite;
    out.isDemandCommit = isDemandCommit;
    out.singlePage4k = singlePage4k;
    out.confirmedCommittedWritable =
        coversFullRange &&
        liveCommitted &&
        validCategory &&
        gpuWritable &&
        protAllowsWrite &&
        (!isDemandCommit || singlePage4k);
    return out;
}

bool IsUmaCopyRangeAccessible(UINT64 base, UINT64 len, bool needWrite) noexcept
{
    return pc_compat::mapped_identity::VerifyCpuRangeAccess(base, len, needWrite);
}

bool IsScarlettUmaRangeAccessible(UINT64 rawBase, UINT64 offset, UINT64 len, bool needWrite) noexcept
{
    if (rawBase == 0ull || len == 0ull ||
        offset > UINTPTR_MAX - rawBase || len > UINTPTR_MAX - (rawBase + offset)) {
        return false;
    }
    const UINT64 rawStart = rawBase + offset;
    const UINT64 rawEndLast = rawStart + (len - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        return tAddr != 0ull && len <= UINTPTR_MAX - tAddr &&
               IsUmaCopyRangeAccessible(tAddr, len, needWrite);
    }
    UINT64 curRaw = rawStart;
    UINT64 rem = len;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !IsUmaCopyRangeAccessible(tChunk, chunk, needWrite)) {
            return false;
        }
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}


bool TryRecordPlacedBufferReadback(
    ScarlettCommandList* list, CommandListCoreSideState* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX, UINT dstY, UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source, const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept
{
    if (!side || destination.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT ||
        destination.PlacedFootprint.Footprint.Format == DXGI_FORMAT_UNKNOWN ||
        source.Type != D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        return false;
    }
    auto* const titleBuffer = pc_compat::ScarlettResource::TryFromResource(destination.pResource);
    if (!titleBuffer || !titleBuffer->ActiveCpuAddress()) {
        return false;
    }
    if (!titleBuffer->IsDefaultHeap()) {
        D3D12_HEAP_PROPERTIES prelimDstHeap{};
        if (FAILED(titleBuffer->GetHeapProperties(&prelimDstHeap, nullptr)) ||
            prelimDstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
            return false;
        }
    }
    auto* const dstNative = pc_compat::ScarlettResource::Unwrap(destination.pResource);
    auto* const srcNative = pc_compat::ScarlettResource::Unwrap(source.pResource);
    if (!srcNative || !dstNative || srcNative == dstNative || !list->cachedDesktopDevice) {
        hr = E_INVALIDARG;
        return true;
    }
    const bool projected = titleBuffer->HasBufferProjection();
    // Gen9 footprints are placed on 256-byte title offsets even when their
    // native projection requires a scratch copy to satisfy desktop alignment.
    constexpr UINT64 kScarlettTexturePlacementAlignment = 256ull;
    if (projected && destination.PlacedFootprint.Offset % kScarlettTexturePlacementAlignment != 0ull) {
        hr = E_INVALIDARG;
        return true;
    }
    ComPtr<ID3D12Device> srcDevice;
    ComPtr<ID3D12Device> dstDevice;
    if (FAILED(srcNative->GetDevice(IID_PPV_ARGS(srcDevice.GetAddressOf()))) ||
        FAILED(dstNative->GetDevice(IID_PPV_ARGS(dstDevice.GetAddressOf()))) ||
        srcDevice.Get() != list->cachedDesktopDevice.Get() || srcDevice.Get() != dstDevice.Get()) {
        hr = E_INVALIDARG;
        return true;
    }

    D3D12_HEAP_PROPERTIES dstHeap{};
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr)) ||
        FAILED(GetBufferBackingHeapProperties(*srcNative, &srcHeap, nullptr)) ||
        IsUploadHeapType(dstHeap.Type) ||
        (!titleBuffer->IsDefaultHeap() && dstHeap.Type != D3D12_HEAP_TYPE_READBACK) ||
        srcHeap.Type == D3D12_HEAP_TYPE_READBACK) {
        return false;
    }
    // Guard against over-allocating readback staging for large >= 1 MiB DEFAULT/WC buffers.
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        constexpr UINT64 kMaxDefaultPlacedTexReadbackBytes = 512ull * 1024ull;
        const auto& fp = destination.PlacedFootprint.Footprint;
        const UINT64 estHeight = sourceBox && sourceBox->bottom > sourceBox->top
            ? static_cast<UINT64>(sourceBox->bottom - sourceBox->top)
            : static_cast<UINT64>(fp.Height);
        if (estHeight > 0ull && fp.RowPitch > 0u &&
            (estHeight > kMaxDefaultPlacedTexReadbackBytes / static_cast<UINT64>(fp.RowPitch))) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
            return false;
        }
    }

    pc_compat::PlacedBufferReadback readback;
    hr = pc_compat::PreparePlacedBufferReadback(
        *srcDevice.Get(), *titleBuffer, *dstNative, *srcNative, destination.PlacedFootprint,
        dstX, dstY, dstZ, source.SubresourceIndex, sourceBox, readback);
    if (hr == S_FALSE) {
        return false;
    }
    if (FAILED(hr)) {
        return true;
    }
    auto nativeDestination = destination;
    nativeDestination.pResource = dstNative;
    UINT64 nativeDataOffset = readback.destinationOffset;
    if (projected) {
        const UINT64 nativeWidth = dstNative->GetDesc().Width;
        const UINT64 dataSpan = readback.DestinationSpan();
        if (!titleBuffer->TranslateBufferRange(nativeDataOffset, dataSpan) ||
            nativeDataOffset > nativeWidth || dataSpan > nativeWidth - nativeDataOffset) {
            hr = E_INVALIDARG;
            return true;
        }
        const auto& fp = destination.PlacedFootprint.Footprint;
        const UINT pixelBytes = readback.rowBytes / (readback.sourceBox.right - readback.sourceBox.left);
        const UINT64 footprintSpan = static_cast<UINT64>(fp.Height - 1u) * fp.RowPitch +
            static_cast<UINT64>(fp.Width) * pixelBytes;
        UINT64 nativeFootprintOffset = destination.PlacedFootprint.Offset;
        const UINT64 logicalWidth = titleBuffer->ScarlettDesc().Width;
        const bool directlyAddressable =
            nativeFootprintOffset <= logicalWidth && footprintSpan <= logicalWidth - nativeFootprintOffset &&
            titleBuffer->TranslateBufferRange(nativeFootprintOffset, footprintSpan) &&
            nativeFootprintOffset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0ull &&
            nativeFootprintOffset <= nativeWidth && footprintSpan <= nativeWidth - nativeFootprintOffset;
        if (!readback.scratch && !directlyAddressable) {
            // Preparation checked the title-relative footprint. A native
            // projection may require row copies even when that offset aligned.
            const auto scratchDesc = readback.readback->GetDesc();
            const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
            hr = srcDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &scratchDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(readback.scratch.GetAddressOf()));
            if (FAILED(hr)) return true;
        }
        nativeDestination.PlacedFootprint.Offset = nativeFootprintOffset;
    }
    if (!IsScarlettUmaRangeAccessible(reinterpret_cast<UINT_PTR>(readback.titleBacking),
                                     readback.destinationOffset, readback.DestinationSpan(), true)) {
        return false;
    }
    if (!readback.CaptureMappingGeneration()) return false;
    try {
        side->placedBufferReadbacks.push_back(std::move(readback));
    } catch (const std::bad_alloc&) {
        hr = E_OUTOFMEMORY;
        return true;
    }
    pc_compat::NotePlacedBufferReadbackQueued();

    const auto& recorded = side->placedBufferReadbacks.back();
    CommonCopyBarrierContext barriers{};
    if (dstHeap.Type != D3D12_HEAP_TYPE_READBACK) {
        barriers.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_COPY_DEST, side,
                               list->computeRecording.UmaPoolStateBeforeCopy(dstNative));
    }
    if (HasClearRestoreCommonTag(srcNative, side)) {
        barriers.AddTransition(srcNative, source.SubresourceIndex, D3D12_RESOURCE_STATE_COPY_SOURCE, side);
    }
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), srcNative, true, &barriers);
    if (projected && recorded.scratch) {
        // The queued copy keeps its title offset for CPU publication. The
        // scratch recorder addresses the projected native rows instead.
        auto nativeReadback = recorded;
        nativeReadback.destinationOffset = nativeDataOffset;
        pc_compat::RecordPlacedBufferReadback(
            *list->desktop.Get(), nativeReadback, nativeDestination, dstX, dstY, source.SubresourceIndex);
    } else {
        pc_compat::RecordPlacedBufferReadback(
            *list->desktop.Get(), recorded, nativeDestination, dstX, dstY, source.SubresourceIndex);
    }
    barriers.Restore(list->desktop.Get());
    auto& ownership = pc_compat::GpuWrittenResourceTracker::Instance();
    if (projected && recorded.rowBytes != recorded.titlePitch) {
        for (UINT row = 0u; row < recorded.hostFootprint.Footprint.Height; ++row) {
            const UINT64 rowOffset = nativeDataOffset + static_cast<UINT64>(row) * recorded.titlePitch;
            ownership.MarkWritten(dstNative, rowOffset, rowOffset + recorded.rowBytes);
        }
    } else {
        ownership.MarkWritten(dstNative, nativeDataOffset, nativeDataOffset + recorded.DestinationSpan());
    }
    side->placedBufferReadbacks.back().destinationWriteEpoch = ownership.QueryWriteEpoch(dstNative);
    if (projected) list->NotifyIndirectClampBarrierOrWrite(dstNative);
    g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

bool CopyFromScarlettUmaCpu(void* dstHost, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (!dstHost || rawSrcBase == 0ull || bytes == 0ull ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return false;
    }
    const UINT64 rawStart = rawSrcBase + srcOffset;
    const UINT64 rawEndLast = rawStart + (bytes - 1ull);
    if ((rawStart >> 16) == (rawEndLast >> 16)) {
        const UINT64 tAddr = pc_compat::TranslateScarlettUmaAlias(rawStart);
        if (tAddr == 0ull || bytes > UINTPTR_MAX - tAddr) {
            return false;
        }
        return FastSehCopyCurrentProcessMemory(
            dstHost,
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(tAddr)),
            static_cast<SIZE_T>(bytes));
    }
    auto* outBytes = static_cast<std::byte*>(dstHost);
    UINT64 curRaw = rawStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 pageRem = 0x10000ull - (curRaw & 0xFFFFull);
        const UINT64 chunk = (rem < pageRem) ? rem : pageRem;
        const UINT64 tChunk = pc_compat::TranslateScarlettUmaAlias(curRaw);
        if (tChunk == 0ull || chunk > UINTPTR_MAX - tChunk ||
            !FastSehCopyCurrentProcessMemory(
                outBytes,
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tChunk)),
                static_cast<SIZE_T>(chunk))) {
            return false;
        }
        outBytes += chunk;
        curRaw += chunk;
        rem -= chunk;
    }
    return true;
}

struct SmallReadbackSlab {
    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    UINT64 capacity = 0ull;
    UINT64 cursor = 0ull;
    UINT64 lastUsedSeq = 0ull;
    std::weak_ptr<pc_compat::ScarlettVramBudget> budgetWeak;
    bool accountedInBudget = false;

    ~SmallReadbackSlab() noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            static_cast<void>(buffer.Detach());
            return;
        }
        buffer.Reset();
        if (accountedInBudget && capacity > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                budget->RecordStagingFree(capacity);
            }
            accountedInBudget = false;
        }
    }
};

class SmallReadbackStagingPool final {
public:
    static constexpr UINT64 kInitialSlabBytes = 1ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kSlabGranularityBytes = 64ull * 1024ull;
    static constexpr UINT64 kSliceAlignBytes = 256ull;
    static constexpr size_t kMaxIdleSlabsToKeep = 12u;
    static constexpr size_t kMaxTotalSlabs = 48u;

    static SmallReadbackStagingPool& Instance() noexcept
    {
        static SmallReadbackStagingPool s_pool;
        return s_pool;
    }

    UINT64 OneShotFallbackCount() const noexcept
    {
        return oneShotFallbacks_.load(std::memory_order_relaxed);
    }

    UINT64 SlabCreateCount() const noexcept
    {
        return slabCreates_.load(std::memory_order_relaxed);
    }

    bool AcquireSlice(
        ID3D12Device* device,
        UINT64 sizeBytes,
        ComPtr<ID3D12Resource>& outBuf,
        UINT64& outOffset) noexcept
    {
        outBuf.Reset();
        outOffset = 0ull;
        if (!device || sizeBytes == 0ull) {
            return false;
        }
        if (sizeBytes > kMaxSlabBytes) {
            if (sizeBytes > UINT64_MAX - 4095ull) {
                return false;
            }
            const UINT64 allocBytes = (sizeBytes + 4095ull) & ~4095ull;
            return SUCCEEDED(CreateReadbackBuffer(device, allocBytes, outBuf)) && outBuf != nullptr;
        }

        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        bool needCreateSlab = false;
        bool needOneShot = false;
        UINT64 targetSlabBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++useSeq_;

            // O(1) fast path: bump-allocate from the most recently used slab
            // without running per-slab IsComExclusivelyOwned COM refcount probes.
            if (activeHint_ < slabs_.size()) {
                auto& hinted = slabs_[activeHint_];
                if (hinted && hinted->buffer && hinted->deviceKey == device) {
                    const UINT64 alignedOff =
                        (hinted->cursor + (kSliceAlignBytes - 1ull)) & ~(kSliceAlignBytes - 1ull);
                    if (alignedOff <= hinted->capacity && sizeBytes <= hinted->capacity - alignedOff) {
                        outBuf = hinted->buffer;
                        outOffset = alignedOff;
                        hinted->cursor = alignedOff + sizeBytes;
                        hinted->lastUsedSeq = useSeq_;
                        return true;
                    }
                }
            }

            size_t chosenIdx = SIZE_MAX;
            SmallReadbackSlab* chosen = nullptr;
            UINT64 chosenOffset = 0ull;
            size_t idleCount = 0u;

            for (size_t idx = 0u; idx < slabs_.size(); ++idx) {
                auto& slab = slabs_[idx];
                if (!slab || !slab->buffer) {
                    continue;
                }
                const bool idle = pc_compat::pool_core::IsComExclusivelyOwned(slab->buffer.Get());
                if (idle) {
                    slab->cursor = 0ull;
                    ++idleCount;
                }
                if (slab->deviceKey != device) {
                    continue;
                }
                const UINT64 alignedOff =
                    (slab->cursor + (kSliceAlignBytes - 1ull)) & ~(kSliceAlignBytes - 1ull);
                if (alignedOff <= slab->capacity && sizeBytes <= slab->capacity - alignedOff) {
                    if (!chosen || (slab->cursor > 0ull && chosen->cursor == 0ull) ||
                        (slab->cursor > 0ull && slab->lastUsedSeq > chosen->lastUsedSeq)) {
                        chosen = slab.get();
                        chosenIdx = idx;
                        chosenOffset = alignedOff;
                    }
                }
            }

            if (!chosen) {
                if (slabs_.size() >= kMaxTotalSlabs) {
                    needOneShot = true;
                } else {
                    const UINT64 roundedSize =
                        (sizeBytes + (kSlabGranularityBytes - 1ull)) & ~(kSlabGranularityBytes - 1ull);
                    targetSlabBytes =
                        (std::min)(kMaxSlabBytes, (std::max)(roundedSize, nextSlabBytes_));
                    needCreateSlab = true;
                }
            } else {
                outBuf = chosen->buffer;
                outOffset = chosenOffset;
                chosen->cursor = chosenOffset + sizeBytes;
                chosen->lastUsedSeq = useSeq_;
                activeHint_ = chosenIdx;

                if (idleCount > kMaxIdleSlabsToKeep) {
                    size_t toDrop = idleCount - kMaxIdleSlabsToKeep;
                    for (auto it = slabs_.begin(); it != slabs_.end() && toDrop > 0u;) {
                        const auto& s = *it;
                        if (s && s.get() != chosen && s->buffer && s->cursor == 0ull &&
                            pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                            try {
                                dropped.push_back(std::move(*it));
                                it = slabs_.erase(it);
                                --toDrop;
                            } catch (...) {
                                break;
                            }
                        } else {
                            ++it;
                        }
                    }
                    activeHint_ = 0u;
                    for (size_t idx = 0u; idx < slabs_.size(); ++idx) {
                        if (slabs_[idx].get() == chosen) {
                            activeHint_ = idx;
                            break;
                        }
                    }
                }
            }
        }
        dropped.clear();

        if (needCreateSlab) {
            // Allocate new readback slab outside mutex_ so other recording threads never stall.
            auto created = CreateSlab(device, targetSlabBytes);
            if (!created || !created->buffer) {
                return false;
            }
            slabCreates_.fetch_add(1ull, std::memory_order_relaxed);
            outBuf = created->buffer;
            outOffset = 0ull;
            created->cursor = sizeBytes;
            std::unique_ptr<SmallReadbackSlab> overflowDrop;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++useSeq_;
                created->lastUsedSeq = useSeq_;
                if (nextSlabBytes_ < kMaxSlabBytes) {
                    const UINT64 grown = (std::max)(nextSlabBytes_, targetSlabBytes);
                    nextSlabBytes_ = (grown <= (kMaxSlabBytes / 2ull)) ? (grown * 2ull) : kMaxSlabBytes;
                }
                if (slabs_.size() < kMaxTotalSlabs) {
                    try {
                        slabs_.push_back(std::move(created));
                        activeHint_ = slabs_.size() - 1u;
                    } catch (...) {
                        overflowDrop = std::move(created);
                    }
                } else {
                    overflowDrop = std::move(created);
                }
            }
            overflowDrop.reset();
            return outBuf != nullptr;
        }
        if (needOneShot) {
            if (sizeBytes > UINT64_MAX - 4095ull) {
                return false;
            }
            oneShotFallbacks_.fetch_add(1ull, std::memory_order_relaxed);
            const UINT64 allocBytes = (sizeBytes + 4095ull) & ~4095ull;
            return SUCCEEDED(CreateReadbackBuffer(device, allocBytes, outBuf)) && outBuf != nullptr;
        }
        return outBuf != nullptr;
    }

    UINT64 TrimToBytes(UINT64 targetIdleBytes) noexcept
    {
        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        UINT64 freedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            UINT64 idleBytes = 0ull;
            for (const auto& s : slabs_) {
                if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    idleBytes += s->capacity;
                }
            }
            while (idleBytes > targetIdleBytes) {
                auto victimIt = slabs_.end();
                UINT64 oldestSeq = UINT64_MAX;
                for (auto it = slabs_.begin(); it != slabs_.end(); ++it) {
                    const auto& s = *it;
                    if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get()) &&
                        s->lastUsedSeq < oldestSeq) {
                        oldestSeq = s->lastUsedSeq;
                        victimIt = it;
                    }
                }
                if (victimIt == slabs_.end()) {
                    break;
                }
                const UINT64 bytes = (*victimIt)->capacity;
                idleBytes = (idleBytes >= bytes) ? (idleBytes - bytes) : 0ull;
                freedBytes += bytes;
                try {
                    dropped.push_back(std::move(*victimIt));
                } catch (...) {
                    freedBytes -= bytes;
                    break;
                }
                slabs_.erase(victimIt);
            }
            activeHint_ = 0u;
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
        return freedBytes;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<std::unique_ptr<SmallReadbackSlab>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = slabs_.begin(); it != slabs_.end();) {
                if (*it && (*it)->deviceKey == device) {
                    try {
                        dropped.push_back(std::move(*it));
                    } catch (...) {
                    }
                    it = slabs_.erase(it);
                } else {
                    ++it;
                }
            }
            activeHint_ = 0u;
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
    }

private:
    static HRESULT CreateReadbackBuffer(
        ID3D12Device* device, UINT64 widthBytes, ComPtr<ID3D12Resource>& outBuf) noexcept
    {
        outBuf.Reset();
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = 1u;
        heap.VisibleNodeMask = 1u;
        return device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()));
    }

    static std::unique_ptr<SmallReadbackSlab> CreateSlab(
        ID3D12Device* device, UINT64 slabBytes) noexcept
    {
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(CreateReadbackBuffer(device, slabBytes, buffer)) || !buffer) {
            return nullptr;
        }
        auto slab = std::unique_ptr<SmallReadbackSlab>(new (std::nothrow) SmallReadbackSlab());
        if (!slab) {
            return nullptr;
        }
        slab->deviceKey = device;
        slab->buffer = std::move(buffer);
        slab->capacity = slabBytes;
        slab->cursor = 0ull;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            budget->RecordStagingAlloc(slabBytes);
            slab->budgetWeak = budget;
            slab->accountedInBudget = true;
        }
        return slab;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<SmallReadbackSlab>> slabs_;
    UINT64 useSeq_ = 0ull;
    UINT64 nextSlabBytes_ = kInitialSlabBytes;
    std::atomic<UINT64> oneShotFallbacks_{0ull};
    std::atomic<UINT64> slabCreates_{0ull};
    size_t activeHint_ = 0u;
};

__declspec(noinline) bool SehMemmove(void* dst, const void* src, SIZE_T bytes) noexcept
{
    __try {
        std::memmove(dst, src, bytes);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool MirrorScarlettUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    if (rawDstBase == 0ull || rawSrcBase == 0ull || bytes == 0ull ||
        dstOffset > UINTPTR_MAX - rawDstBase || bytes > UINTPTR_MAX - (rawDstBase + dstOffset) ||
        srcOffset > UINTPTR_MAX - rawSrcBase || bytes > UINTPTR_MAX - (rawSrcBase + srcOffset)) {
        return false;
    }
    const UINT64 rawDstStart = rawDstBase + dstOffset;
    const UINT64 rawSrcStart = rawSrcBase + srcOffset;
    const UINT64 rawDstEndLast = rawDstStart + (bytes - 1ull);
    const UINT64 rawSrcEndLast = rawSrcStart + (bytes - 1ull);
    if ((rawDstStart >> 16) == (rawDstEndLast >> 16) &&
        (rawSrcStart >> 16) == (rawSrcEndLast >> 16)) {
        const UINT64 tDst = pc_compat::TranslateScarlettUmaAlias(rawDstStart);
        const UINT64 tSrc = pc_compat::TranslateScarlettUmaAlias(rawSrcStart);
        if (tDst == 0ull || tSrc == 0ull ||
            bytes > UINTPTR_MAX - tDst || bytes > UINTPTR_MAX - tSrc ||
            !IsUmaCopyRangeAccessible(tSrc, bytes, /*needWrite=*/false) ||
            !IsUmaCopyRangeAccessible(tDst, bytes, /*needWrite=*/true)) {
            return false;
        }
        return SehMemmove(
            reinterpret_cast<void*>(static_cast<UINT_PTR>(tDst)),
            reinterpret_cast<const void*>(static_cast<UINT_PTR>(tSrc)),
            static_cast<size_t>(bytes));
    }
    UINT64 curDst = rawDstStart;
    UINT64 curSrc = rawSrcStart;
    UINT64 rem = bytes;
    while (rem > 0ull) {
        const UINT64 dstPageRem = 0x10000ull - (curDst & 0xFFFFull);
        const UINT64 srcPageRem = 0x10000ull - (curSrc & 0xFFFFull);
        UINT64 chunk = (dstPageRem < srcPageRem) ? dstPageRem : srcPageRem;
        if (rem < chunk) {
            chunk = rem;
        }
        const UINT64 tDst = pc_compat::TranslateScarlettUmaAlias(curDst);
        const UINT64 tSrc = pc_compat::TranslateScarlettUmaAlias(curSrc);
        if (tDst == 0ull || tSrc == 0ull ||
            chunk > UINTPTR_MAX - tDst || chunk > UINTPTR_MAX - tSrc ||
            !IsUmaCopyRangeAccessible(tSrc, chunk, /*needWrite=*/false) ||
            !IsUmaCopyRangeAccessible(tDst, chunk, /*needWrite=*/true) ||
            !SehMemmove(
                reinterpret_cast<void*>(static_cast<UINT_PTR>(tDst)),
                reinterpret_cast<const void*>(static_cast<UINT_PTR>(tSrc)),
                static_cast<size_t>(chunk))) {
            return false;
        }
        curDst += chunk;
        curSrc += chunk;
        rem -= chunk;
    }
    return true;
}

struct UmaCopyStagingSlab {
    ID3D12Device* deviceKey = nullptr;
    ComPtr<ID3D12Resource> buffer;
    std::byte* mapped = nullptr;
    UINT64 capacity = 0ull;
    UINT64 cursor = 0ull;
    UINT64 lastUsedSeq = 0ull;
    bool isGpuUploadHeap = false;
    std::weak_ptr<pc_compat::ScarlettVramBudget> budgetWeak;
    bool accountedInBudget = false;

    ~UmaCopyStagingSlab() noexcept
    {
        if (pc_compat::pool_core::IsProcessShuttingDown()) {
            mapped = nullptr;
            static_cast<void>(buffer.Detach());
            return;
        }
        pc_compat::pool_core::SafeUnmapIfSoleOwner(buffer.Get(), mapped);
        mapped = nullptr;
        buffer.Reset();
        if (accountedInBudget && capacity > 0ull) {
            if (auto budget = budgetWeak.lock()) {
                if (isGpuUploadHeap) {
                    budget->RecordPooledGpuUploadFree(capacity);
                } else {
                    budget->RecordStagingFree(capacity);
                }
            }
            accountedInBudget = false;
        }
    }
};

class UmaCopyStagingPool final {
public:
    static constexpr UINT64 kInitialSlabBytes = 1ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxSlabBytes = 8ull * 1024ull * 1024ull;
    static constexpr UINT64 kSlabGranularityBytes = 64ull * 1024ull;
    static constexpr UINT64 kFallbackBarCopyBytes = 64ull * 1024ull;
    static constexpr UINT64 kMaxOneShotBarCopyBytes = 64ull * 1024ull * 1024ull;
    static constexpr UINT64 kFallbackMaxBarBudgetBytes = 16ull * 1024ull * 1024ull;
    static constexpr size_t kMaxIdleSlabsToKeep = 2u;

    static UmaCopyStagingPool& Instance() noexcept
    {
        static UmaCopyStagingPool s_pool;
        return s_pool;
    }

    bool AcquireSlice(
        ID3D12Device* device,
        UINT64 sizeBytes,
        UINT64 alignment,
        bool allowBar,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        UINT64& outOffset,
        bool& outNeedsUnmap) noexcept
    {
        outResource.Reset();
        outMapped = nullptr;
        outOffset = 0ull;
        outNeedsUnmap = false;
        if (!device || sizeBytes == 0ull) {
            return false;
        }
        const auto headroom = pc_compat::QueryDynamicGpuUploadHeadroom(device, nullptr, kMaxSlabBytes);
        const UINT64 effectiveAlign = (alignment > 16ull) ? alignment : 16ull;
        if (sizeBytes > kMaxSlabBytes) {
            const bool tryOneShotBar =
                allowBar &&
                headroom.hardwareSupported &&
                headroom.hasBudget &&
                !headroom.localVramUnderPressure &&
                sizeBytes <= kMaxOneShotBarCopyBytes &&
                sizeBytes <= headroom.maxSingleDirectUploadBytes &&
                sizeBytes <= headroom.availableLocalUploadHeadroomBytes;
            bool usedOneShotBar = false;
            if (!CreateOneShotStaging(device, sizeBytes, tryOneShotBar,
                                      outResource, outMapped, outNeedsUnmap, usedOneShotBar)) {
                return false;
            }
            auto& stagedBytes = usedOneShotBar ? g_umaCopySyncTelemetry.barCopyBytes
                                               : g_umaCopySyncTelemetry.systemCopyBytes;
            stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);
            return true;
        }

        const UINT64 dynamicMaxBarCopyBytes =
            headroom.hasBudget ? headroom.maxBarCopyBytes : kFallbackBarCopyBytes;
        const UINT64 dynamicMaxBarBudgetBytes =
            headroom.hasBudget ? headroom.maxBarStagingBudgetBytes : kFallbackMaxBarBudgetBytes;
        const bool preferBar =
            allowBar &&
            headroom.hardwareSupported &&
            !headroom.localVramUnderPressure &&
            dynamicMaxBarBudgetBytes >= kInitialSlabBytes &&
            sizeBytes <= dynamicMaxBarCopyBytes;
        std::lock_guard<std::mutex> lock(mutex_);
        ++useSeq_;

        UmaCopyStagingSlab* chosen = nullptr;
        UINT64 chosenOffset = 0ull;
        UmaCopyStagingSlab* systemFallback = nullptr;
        UINT64 systemOffset = 0ull;
        UINT64 barBytes = 0ull;
        size_t idleCount = 0u;

        for (auto& slab : slabs_) {
            if (!slab || !slab->buffer || !slab->mapped) {
                continue;
            }
            const bool idle = pc_compat::pool_core::IsComExclusivelyOwned(slab->buffer.Get());
            if (idle) {
                slab->cursor = 0ull;
                ++idleCount;
            }
            if (slab->deviceKey != device) {
                continue;
            }
            if (slab->isGpuUploadHeap) {
                barBytes += slab->capacity;
            }
            const UINT64 alignedOff = (slab->cursor + (effectiveAlign - 1ull)) & ~(effectiveAlign - 1ull);
            if (alignedOff <= slab->capacity && sizeBytes <= slab->capacity - alignedOff) {
                if (slab->isGpuUploadHeap != preferBar) {
                    if (!slab->isGpuUploadHeap) {
                        systemFallback = slab.get();
                        systemOffset = alignedOff;
                    }
                    continue;
                }
                if (!chosen || (slab->cursor > 0ull && chosen->cursor == 0ull) ||
                    (slab->lastUsedSeq > chosen->lastUsedSeq && slab->cursor > 0ull)) {
                    chosen = slab.get();
                    chosenOffset = alignedOff;
                }
            }
        }

        // Grow pooled slabs geometrically (1 MiB -> 8 MiB) so light UMA copy workloads
        // do not commit 8-16 MiB upfront.
        const UINT64 roundedSize =
            (sizeBytes + (kSlabGranularityBytes - 1ull)) & ~(kSlabGranularityBytes - 1ull);
        const UINT64 targetSlabBytes =
            (std::min)(kMaxSlabBytes, (std::max)(roundedSize, nextSlabBytes_));

        bool canCreateBar = false;
        if (!chosen && preferBar &&
            targetSlabBytes <= dynamicMaxBarBudgetBytes &&
            barBytes <= dynamicMaxBarBudgetBytes - targetSlabBytes) {
            if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
                canCreateBar = budget->HasLocalUploadRoom(targetSlabBytes);
            } else if (!headroom.hasBudget) {
                canCreateBar = true;
            }
        }
        if (!chosen && !canCreateBar && systemFallback) {
            chosen = systemFallback;
            chosenOffset = systemOffset;
        }
        if (!chosen) {
            auto created = CreateSlab(device, targetSlabBytes, canCreateBar);
            if (!created) {
                return false;
            }
            if (created->isGpuUploadHeap) {
                barBytes += created->capacity;
            }
            if (nextSlabBytes_ < kMaxSlabBytes) {
                const UINT64 grown = (std::max)(nextSlabBytes_, targetSlabBytes);
                nextSlabBytes_ = (grown <= (kMaxSlabBytes / 2ull)) ? (grown * 2ull) : kMaxSlabBytes;
            }
            try {
                slabs_.push_back(std::move(created));
            } catch (...) {
                return false;
            }
            chosen = slabs_.back().get();
            chosenOffset = 0ull;
        }

        outResource = chosen->buffer;
        outMapped = chosen->mapped + chosenOffset;
        outOffset = chosenOffset;
        chosen->cursor = chosenOffset + sizeBytes;
        chosen->lastUsedSeq = useSeq_;
        auto& stagedBytes = chosen->isGpuUploadHeap ? g_umaCopySyncTelemetry.barCopyBytes
                                                   : g_umaCopySyncTelemetry.systemCopyBytes;
        stagedBytes.fetch_add(sizeBytes, std::memory_order_relaxed);

        if (barBytes > dynamicMaxBarBudgetBytes) {
            for (auto it = slabs_.begin(); it != slabs_.end() && barBytes > dynamicMaxBarBudgetBytes;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->deviceKey == device && s->isGpuUploadHeap && s->buffer &&
                    s->cursor == 0ull && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    const UINT64 cap = s->capacity;
                    it = slabs_.erase(it);
                    barBytes = (barBytes >= cap) ? (barBytes - cap) : 0ull;
                    if (idleCount > 0u) {
                        --idleCount;
                    }
                } else {
                    ++it;
                }
            }
        }

        if (idleCount > kMaxIdleSlabsToKeep) {
            size_t dropped = 0u;
            const size_t toDrop = idleCount - kMaxIdleSlabsToKeep;
            for (auto it = slabs_.begin(); it != slabs_.end() && dropped < toDrop;) {
                const auto& s = *it;
                if (s && s.get() != chosen && s->buffer &&
                    s->cursor == 0ull && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    it = slabs_.erase(it);
                    ++dropped;
                } else {
                    ++it;
                }
            }
        }
        return true;
    }

    UINT64 TrimIdle(UINT64 targetIdleBytes) noexcept
    {
        std::vector<std::unique_ptr<UmaCopyStagingSlab>> dropped;
        UINT64 freedBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            UINT64 idleBytes = 0ull;
            for (const auto& s : slabs_) {
                if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get())) {
                    idleBytes += s->capacity;
                }
            }
            while (idleBytes > targetIdleBytes) {
                auto victimIt = slabs_.end();
                UINT64 oldestSeq = UINT64_MAX;
                for (auto it = slabs_.begin(); it != slabs_.end(); ++it) {
                    const auto& s = *it;
                    if (s && s->buffer && pc_compat::pool_core::IsComExclusivelyOwned(s->buffer.Get()) &&
                        s->lastUsedSeq < oldestSeq) {
                        oldestSeq = s->lastUsedSeq;
                        victimIt = it;
                    }
                }
                if (victimIt == slabs_.end()) {
                    break;
                }
                const UINT64 bytes = (*victimIt)->capacity;
                idleBytes = (idleBytes >= bytes) ? (idleBytes - bytes) : 0ull;
                freedBytes += bytes;
                try {
                    dropped.push_back(std::move(*victimIt));
                } catch (...) {
                    freedBytes -= bytes;
                    break;
                }
                slabs_.erase(victimIt);
            }
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
        return freedBytes;
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) {
            return;
        }
        std::vector<std::unique_ptr<UmaCopyStagingSlab>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = slabs_.begin(); it != slabs_.end();) {
                if (*it && (*it)->deviceKey == device) {
                    try {
                        dropped.push_back(std::move(*it));
                    } catch (...) {
                    }
                    it = slabs_.erase(it);
                } else {
                    ++it;
                }
            }
            if (slabs_.empty()) {
                nextSlabBytes_ = kInitialSlabBytes;
            }
        }
        dropped.clear();
    }

private:
    static HRESULT CreateUploadBuffer(
        ID3D12Device* device,
        UINT64 widthBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outBuf,
        bool& outUsedGpuUpload) noexcept
    {
        outBuf.Reset();
        outUsedGpuUpload = false;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = widthBytes;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc = {1u, 0u};
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;

        if (tryGpuUpload) {
            D3D12_HEAP_PROPERTIES gpuHeap{};
            gpuHeap.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
            gpuHeap.CreationNodeMask = 1u;
            gpuHeap.VisibleNodeMask = 1u;
            if (SUCCEEDED(device->CreateCommittedResource(
                    &gpuHeap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(outBuf.GetAddressOf()))) && outBuf) {
                outUsedGpuUpload = true;
                return S_OK;
            }
            outBuf.Reset();
        }

        D3D12_HEAP_PROPERTIES uploadHeap{};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        uploadHeap.CreationNodeMask = 1u;
        uploadHeap.VisibleNodeMask = 1u;
        return device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(outBuf.GetAddressOf()));
    }

    static std::unique_ptr<UmaCopyStagingSlab> CreateSlab(
        ID3D12Device* device, UINT64 slabBytes, bool tryGpuUpload) noexcept
    {
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, slabBytes, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return nullptr;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return nullptr;
        }
        auto slab = std::unique_ptr<UmaCopyStagingSlab>(new (std::nothrow) UmaCopyStagingSlab());
        if (!slab) {
            buffer->Unmap(0u, &emptyRange);
            return nullptr;
        }
        slab->deviceKey = device;
        slab->buffer = std::move(buffer);
        slab->mapped = static_cast<std::byte*>(mappedPtr);
        slab->capacity = slabBytes;
        slab->cursor = 0ull;
        slab->isGpuUploadHeap = usedGpuUpload;
        if (const auto budget = pc_compat::ScarlettVramBudget::GetPrimaryInstance()) {
            if (usedGpuUpload) {
                budget->RecordPooledGpuUploadAlloc(slabBytes);
            } else {
                budget->RecordStagingAlloc(slabBytes);
            }
            slab->budgetWeak = budget;
            slab->accountedInBudget = true;
        }
        if (usedGpuUpload) {
            g_umaCopySyncTelemetry.gpuUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            g_umaCopySyncTelemetry.stdUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        }
        return slab;
    }

    static bool CreateOneShotStaging(
        ID3D12Device* device,
        UINT64 sizeBytes,
        bool tryGpuUpload,
        ComPtr<ID3D12Resource>& outResource,
        std::byte*& outMapped,
        bool& outNeedsUnmap,
        bool& outUsedGpuUpload) noexcept
    {
        outUsedGpuUpload = false;
        if (sizeBytes > UINT64_MAX - 4095ull) {
            return false;
        }
        const UINT64 allocWidth = (sizeBytes + 4095ull) & ~4095ull;
        ComPtr<ID3D12Resource> buffer;
        bool usedGpuUpload = false;
        if (FAILED(CreateUploadBuffer(device, allocWidth, tryGpuUpload,
                                      buffer, usedGpuUpload)) || !buffer) {
            return false;
        }
        void* mappedPtr = nullptr;
        const D3D12_RANGE emptyRange{0, 0};
        if (FAILED(buffer->Map(0u, &emptyRange, &mappedPtr)) || !mappedPtr) {
            return false;
        }
        outResource = std::move(buffer);
        outMapped = static_cast<std::byte*>(mappedPtr);
        outNeedsUnmap = true;
        outUsedGpuUpload = usedGpuUpload;
        return true;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<UmaCopyStagingSlab>> slabs_;
    UINT64 useSeq_ = 0ull;
    UINT64 nextSlabBytes_ = kInitialSlabBytes;
};

bool ComputePlacedFootprintCopySpan(
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed,
    UINT64 srcBufferWidth,
    UINT64& outCopyBytes,
    UINT64& outAllocBytes) noexcept
{
    outCopyBytes = 0ull;
    outAllocBytes = 0ull;
    const auto& fp = placed.Footprint;
    if (placed.Offset >= srcBufferWidth || fp.Width == 0u || fp.Height == 0u || fp.RowPitch == 0u) {
        return false;
    }
    const UINT64 depth = fp.Depth > 0u ? static_cast<UINT64>(fp.Depth) : 1ull;
    UINT64 blockDim = 1ull;
    UINT64 elemOrBlockBytes = 0ull;
    switch (fp.Format) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        blockDim = 4ull;
        elemOrBlockBytes = 8ull;
        break;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        blockDim = 4ull;
        elemOrBlockBytes = 16ull;
        break;
    default:
        blockDim = 1ull;
        elemOrBlockBytes = pc_compat::GpuWrittenResourceTracker::EstimateFormatElementBytes(fp.Format);
        break;
    }
    const UINT64 numRows = (static_cast<UINT64>(fp.Height) + (blockDim - 1ull)) / blockDim;
    if (numRows == 0ull || depth > UINT64_MAX / numRows) {
        return false;
    }
    const UINT64 totalRows = numRows * depth;
    const UINT64 rowPitch = static_cast<UINT64>(fp.RowPitch);
    if (totalRows > UINT64_MAX / rowPitch) {
        return false;
    }
    const UINT64 fullPitchedBytes = totalRows * rowPitch;
    UINT64 lastRowBytes = rowPitch;
    if (elemOrBlockBytes > 0ull) {
        const UINT64 blocksX = (static_cast<UINT64>(fp.Width) + (blockDim - 1ull)) / blockDim;
        if (blocksX <= UINT64_MAX / elemOrBlockBytes) {
            const UINT64 tightLastRow = blocksX * elemOrBlockBytes;
            if (tightLastRow > 0ull && tightLastRow < lastRowBytes) {
                lastRowBytes = tightLastRow;
            }
        }
    }
    const UINT64 minRequiredBytes = (totalRows - 1ull) * rowPitch + lastRowBytes;
    const UINT64 srcAvail = srcBufferWidth - placed.Offset;
    if (srcAvail < minRequiredBytes) {
        return false;
    }
    outCopyBytes = (srcAvail < fullPitchedBytes) ? srcAvail : fullPitchedBytes;
    outAllocBytes = fullPitchedBytes;
    return true;
}

bool IsEligibleUmaCpuCopySourceHeap(pc_compat::ScarlettResource* srcProxy) noexcept
{
    if (!srcProxy) {
        return false;
    }
    if (srcProxy->IsDefaultHeap()) {
        return true;
    }
    if (!srcProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES srcHeap{};
    if (FAILED(srcProxy->GetHeapProperties(&srcHeap, nullptr))) {
        return false;
    }
    if (IsUploadHeapType(srcHeap.Type)) {
        return true;
    }
    if (srcHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
        (srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
         srcHeap.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK)) {
        return true;
    }
    return false;
}

bool TryCopyUmaBufferFromCpuSource(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ScarlettResource* dstProxy,
    const ScarlettResource::NativeBufferBinding& dstBinding,
    UINT64 destOffset,
    ScarlettResource* srcProxy,
    const ScarlettResource::NativeBufferBinding& srcBinding,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept
{
    outHr = S_OK;
    if (!self || self->closed || !self->desktop || bytes == 0ull || (srcProxy && srcProxy == dstProxy)) {
        return false;
    }
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.bufRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const dstNative = dstBinding.native.Get();
    ID3D12Resource* const srcNativeMat = srcBinding.native.Get();
    if (dstNative == srcNativeMat) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    UINT64 sourceGpuOffset = sourceOffset;
    UINT64 destGpuOffset = destOffset;
    // An ordinary CPU upload source can stay lazy. A potential projection
    // must reveal its backing first because another title view can own GPU bytes.
    if (!srcBinding.TranslateRange(sourceGpuOffset, bytes) || !dstBinding.TranslateRange(destGpuOffset, bytes)) {
        outHr = E_INVALIDARG;
        return true;
    }
    // The CPU fills staging; the destination is still written by a GPU copy.
    const auto dstHeapClass = QueryHeapTransitionClassCached(dstNative, side);
    if (dstHeapClass == HeapTransitionClass::Upload) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    if (srcNativeMat &&
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, sourceGpuOffset, bytes)) {
        g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    // A copy from a DEFAULT heap buffer into a READBACK heap buffer is a GPU->CPU readback
    // (e.g., auto-exposure luminance/histogram or GPU counters); never hijack it with stale CPU bytes.
    if (srcProxy->IsDefaultHeap() && dstHeapClass == HeapTransitionClass::Readback) {
        g_umaCopySyncTelemetry.bufRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const D3D12_RESOURCE_DESC dstDesc = dstNative->GetDesc();
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        destGpuOffset > dstDesc.Width || sourceGpuOffset > srcDesc.Width ||
        bytes > dstDesc.Width - destGpuOffset || bytes > srcDesc.Width - sourceGpuOffset) {
        g_umaCopySyncTelemetry.bufRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || sourceOffset > srcCpuBytes || bytes > srcCpuBytes - sourceOffset) {
        g_umaCopySyncTelemetry.bufRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, sourceOffset, bytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ComPtr<ID3D12Resource> stagingRes;
    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, bytes, 16ull, true, stagingRes, stagingPtr, stagingOffset, needsUnmap) ||
        !stagingRes || !stagingPtr) {
        g_umaCopySyncTelemetry.bufRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copiedToStaging = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, sourceOffset, bytes);
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copiedToStaging ? static_cast<SIZE_T>(bytes) : 0u};
        stagingRes->Unmap(0u, &writtenRange);
    }
    if (!copiedToStaging) {
        g_umaCopySyncTelemetry.bufRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    CommonCopyBarrierContext barrierCtx{};
    if (dstHeapClass == HeapTransitionClass::Transitionable) {
        barrierCtx.AddKnownTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_COPY_DEST, self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
    }
    outHr = native_transfer::Recorder(*self->desktop.Get(), self->transferResources,
        barrierCtx.count ? &CommonCopyBarrierContext::PreSync : nullptr, &barrierCtx, device)
        .CopyNativeBufferRegion(dstNative, destGpuOffset, stagingRes.Get(), stagingOffset, bytes);
    barrierCtx.Restore(self->desktop.Get());
    if (FAILED(outHr)) return true;

    g_umaCopySyncTelemetry.bufCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(bytes, std::memory_order_relaxed);

    const bool dstAllowCpuMirror = dstProxy &&
        (dstProxy->IsDefaultHeap() || dstHeapClass == HeapTransitionClass::Readback);
    const bool predicated = side && side->predicationBuffer;
    bool mirrored = false;
    if (dstAllowCpuMirror && !predicated) {
        void* const rawDstCpu = dstProxy->ActiveCpuAddress();
        const UINT64 dstCpuBytes = dstProxy->ActiveCpuBytes();
        if (rawDstCpu && destOffset <= dstCpuBytes && bytes <= dstCpuBytes - destOffset) {
            const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawDstCpu));
            mirrored = MirrorScarlettUmaCpuToCpu(rawDstAddr, destOffset, rawSrcAddr, sourceOffset, bytes);
            if (mirrored) {
                ++self->cpuCopyMutationEpoch;
                g_umaCopySyncTelemetry.bufDstMirror.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
    }
    if (mirrored) {
        auto& tracker = GpuWrittenResourceTracker::Instance();
        tracker.AdvanceWriteEpoch(dstNative);
        if (IsWritableBufferUseTracked(dstNative)) {
            try {
                self->writableBufferOwnership.push_back({dstNative, {destGpuOffset, destGpuOffset + bytes},
                    WritableBufferOwner::CpuUpload});
            } catch (...) {
                tracker.MarkUnprovenMigrationOwnership(dstNative);
            }
        }
    } else {
        // The CPU view stayed unchanged. Retain the native interval for
        // migration and for later GPU consumers of the destination.
        const auto predicateResult = self->MarkBufferCopyWrite(dstNative, destGpuOffset, destGpuOffset + bytes, predicated);
        if (predicated && dstAllowCpuMirror) {
            // Publish from the retained upload snapshot after GPU execution.
            // The readback format stores row lengths as UINT.
            for (UINT64 done = 0ull; done < bytes && SUCCEEDED(self->recordingStatus);) {
                const UINT64 chunk = (std::min)(bytes - done, static_cast<UINT64>(UINT_MAX));
                TryQueueBufferCpuReadback(self, side, dstProxy, dstNative, destOffset + done,
                    destGpuOffset + done, chunk, {.predicatedCopy = true, .stagedUpload = stagingRes.Get(),
                    .stagedUploadOffset = stagingOffset + done, .predicateResult = predicateResult});
                done += chunk;
            }
        }
    }
    return true;
}

bool TryStageUmaPlacedTextureSource(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept
{
    outStagedLoc = rawSrcLoc;
    outStagingKeepAlive.Reset();
    if (!self || self->closed || !self->desktop ||
        rawSrcLoc.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT || !rawSrcLoc.pResource) {
        return false;
    }
    pc_compat::ScarlettResource* const srcProxy = pc_compat::ScarlettResource::TryFromResource(rawSrcLoc.pResource);
    if (!IsEligibleUmaCpuCopySourceHeap(srcProxy)) {
        g_umaCopySyncTelemetry.texPlacedRejProxy.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    ID3D12Resource* const srcNativeMat = srcProxy->NativeResourceIfMaterialized();
    if (!checkedProjectedSpan && srcNativeMat && srcProxy->HasBufferProjection()) {
        // The caller must evaluate the placed rows using the newly published
        // native origin before choosing between CPU staging and a native copy.
        return false;
    }
    const D3D12_RESOURCE_DESC srcDesc = srcNativeMat && !checkedProjectedSpan
        ? srcNativeMat->GetDesc() : srcProxy->ScarlettDesc();
    if (srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    UINT64 copyBytes = checkedProjectedSpan;
    UINT64 allocBytes = checkedProjectedSpan;
    if (!checkedProjectedSpan &&
        (!ComputePlacedFootprintCopySpan(rawSrcLoc.PlacedFootprint, srcDesc.Width, copyBytes, allocBytes) ||
         copyBytes == 0ull || allocBytes == 0ull)) {
        g_umaCopySyncTelemetry.texPlacedRejDesc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 srcOffset = rawSrcLoc.PlacedFootprint.Offset;
    // The projected caller already checked GPU ownership at each native row
    // involved in this copy. Read the CPU mirror at the original title offset.
    if (!checkedProjectedSpan && srcNativeMat &&
        pc_compat::GpuWrittenResourceTracker::Instance().IsRangeWritten(srcNativeMat, srcOffset, copyBytes)) {
        g_umaCopySyncTelemetry.texPlacedRejGpuWr.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    void* const rawSrcCpu = srcProxy->ActiveCpuAddress();
    const UINT64 srcCpuBytes = srcProxy->ActiveCpuBytes();
    if (!rawSrcCpu || srcOffset > srcCpuBytes || copyBytes > srcCpuBytes - srcOffset) {
        g_umaCopySyncTelemetry.texPlacedRejCpuBnd.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const UINT64 rawSrcAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(rawSrcCpu));
    if (!IsScarlettUmaRangeAccessible(rawSrcAddr, srcOffset, copyBytes, /*needWrite=*/false)) {
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fallbackDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fallbackDev.GetAddressOf())))) {
        device = fallbackDev.Get();
    }
    if (!device) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    std::byte* stagingPtr = nullptr;
    UINT64 stagingOffset = 0ull;
    bool needsUnmap = false;
    if (!UmaCopyStagingPool::Instance().AcquireSlice(
            device, allocBytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, false,
            outStagingKeepAlive, stagingPtr, stagingOffset, needsUnmap) ||
        !outStagingKeepAlive || !stagingPtr) {
        g_umaCopySyncTelemetry.texPlacedRejStage.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    const bool copied = CopyFromScarlettUmaCpu(stagingPtr, rawSrcAddr, srcOffset, copyBytes);
    if (copied && allocBytes > copyBytes) {
        std::memset(stagingPtr + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
    }
    if (needsUnmap) {
        const D3D12_RANGE writtenRange{0, copied ? static_cast<SIZE_T>(allocBytes) : 0u};
        outStagingKeepAlive->Unmap(0u, &writtenRange);
    }
    if (!copied) {
        outStagingKeepAlive.Reset();
        g_umaCopySyncTelemetry.texPlacedRejCpuAcc.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }
    outStagedLoc = rawSrcLoc;
    outStagedLoc.pResource = outStagingKeepAlive.Get();
    outStagedLoc.PlacedFootprint.Offset = stagingOffset;
    g_umaCopySyncTelemetry.texCpuSrc.fetch_add(1ull, std::memory_order_relaxed);
    g_umaCopySyncTelemetry.cpuBytes.fetch_add(copyBytes, std::memory_order_relaxed);
    return true;
}

} // namespace

namespace cmdlist_core_detail {

std::atomic<bool> g_cmdListGpuActiveShuttingDown{false};
std::atomic<uint32_t> g_listsWithPendingBarriers{0u};

CmdListGpuActivePool::~CmdListGpuActivePool()
{
    if (mappedReadback && readback) {
        const D3D12_RANGE noWrite{0u, 0u};
        readback->Unmap(0u, &noWrite);
    }
}

uint32_t CmdListGpuActivePool::AllocateSlot() noexcept
{
    const uint32_t start = nextWord.fetch_add(1u, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kSlotWords; ++i) {
        const uint32_t word = (start + i) % kSlotWords;
        UINT64 bits = occupied[word].load(std::memory_order_relaxed);
        while (bits != UINT64_MAX) {
            const uint32_t bit = static_cast<uint32_t>(std::countr_zero(~bits));
            if (occupied[word].compare_exchange_weak(bits, bits | (UINT64{1} << bit),
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return word * 64u + bit;
            }
        }
    }
    return UINT32_MAX;
}

void CmdListGpuActivePool::FreeSlot(uint32_t slot) noexcept
{
    occupied[slot / 64u].fetch_and(~(UINT64{1} << (slot % 64u)), std::memory_order_release);
}

CmdListGpuActiveLease::CmdListGpuActiveLease(
    const std::shared_ptr<CmdListGpuActivePool>& p, uint32_t s) noexcept
    : pool(p), slot(s)
{
}

HRESULT STDMETHODCALLTYPE CmdListGpuActiveLease::QueryInterface(REFIID iid, void** out) noexcept
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
    *out = static_cast<IUnknown*>(this);
    AddRef();
    return S_OK;
}

ULONG STDMETHODCALLTYPE CmdListGpuActiveLease::AddRef() noexcept
{
    return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE CmdListGpuActiveLease::Release() noexcept
{
    const ULONG remaining = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (!remaining) {
        // The last reference is released only after the recording and every
        // in-flight replay are gone. Verify the marker before sampling.
        if (resolved && retirementFence && retirementValue && !pool->failed &&
            pool->mappedReadback && pool->frequencyHz) {
            const UINT64 completed = retirementFence->GetCompletedValue();
            if (completed != UINT64_MAX && completed >= retirementValue) {
                UINT64 ticks[2]{};
                std::memcpy(ticks, pool->mappedReadback + SIZE_T{slot} * sizeof(ticks), sizeof(ticks));
                if (ticks[0] && ticks[1] >= ticks[0]) {
                    const UINT64 delta = ticks[1] - ticks[0];
                    if (delta < pool->frequencyHz * 10ull) {
                        pc_compat::GetScarlettGpuTimestampProfile().RecordSubmitActiveGpuTicks(
                            pool->frequencyHz, delta, true);
                    }
                }
            }
        }
        pool->FreeSlot(slot);
        delete this;
    }
    return remaining;
}

std::shared_ptr<CmdListGpuActivePool> GetOrCreateCmdListGpuActivePool(ScarlettCommandList* self) noexcept
{
    if (!self || !self->desktop || g_cmdListGpuActiveShuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    ID3D12Device* dev = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> devHolder;
    if (!dev) {
        if (FAILED(self->desktop->GetDevice(IID_PPV_ARGS(devHolder.GetAddressOf())))) {
            return nullptr;
        }
        dev = devHolder.Get();
    }
    if (!dev) {
        return nullptr;
    }
    {
        SrwSharedGuard lock(g_cmdListGpuActivePoolLock);
        for (const auto& weak : g_cmdListGpuActivePools) {
            if (auto p = weak.lock(); p && p->deviceKey == dev) {
                return p;
            }
        }
    }
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (auto it = g_cmdListGpuActivePools.begin(); it != g_cmdListGpuActivePools.end();) {
        if (auto p = it->lock()) {
            if (p->deviceKey == dev) return p;
            ++it;
        } else {
            it = g_cmdListGpuActivePools.erase(it);
        }
    }
    std::shared_ptr<CmdListGpuActivePool> pool;
    try {
        pool = std::make_shared<CmdListGpuActivePool>();
    } catch (...) {
        return {};
    }
    pool->deviceKey = dev;
    UINT64 freqHz = pc_compat::GetScarlettGpuTimestampProfile().gpuFrequencyHz.load(std::memory_order_relaxed);
    if (freqHz == 0ull) {
        const D3D12_COMMAND_QUEUE_DESC qDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        ComPtr<ID3D12CommandQueue> tempQueue;
        if (SUCCEEDED(dev->CreateCommandQueue(&qDesc, IID_PPV_ARGS(tempQueue.GetAddressOf()))) && tempQueue) {
            static_cast<void>(tempQueue->GetTimestampFrequency(&freqHz));
        }
    }
    if (freqHz == 0ull) {
        pool->failed = true;
    } else {
        const UINT queryCount = CmdListGpuActivePool::kMaxSlots * 2u;
        const D3D12_QUERY_HEAP_DESC qhDesc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, queryCount, 0u};
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = static_cast<UINT64>(queryCount) * sizeof(UINT64);
        rbDesc.Height = 1u;
        rbDesc.DepthOrArraySize = 1u;
        rbDesc.MipLevels = 1u;
        rbDesc.Format = DXGI_FORMAT_UNKNOWN;
        rbDesc.SampleDesc = {1u, 0u};
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const D3D12_HEAP_PROPERTIES rbHeap{
            D3D12_HEAP_TYPE_READBACK,
            D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
            D3D12_MEMORY_POOL_UNKNOWN,
            1u,
            1u,
        };
        if (FAILED(dev->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(pool->queryHeap.GetAddressOf()))) ||
            FAILED(dev->CreateCommittedResource(
                &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(pool->readback.GetAddressOf())))) {
            pool->queryHeap.Reset();
            pool->readback.Reset();
            pool->failed = true;
        } else {
            const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(rbDesc.Width)};
            void* mapped = nullptr;
            if (FAILED(pool->readback->Map(0u, &readRange, &mapped)) || !mapped) {
                pool->queryHeap.Reset();
                pool->readback.Reset();
                pool->failed = true;
            } else {
                pool->mappedReadback = static_cast<const unsigned char*>(mapped);
                pool->frequencyHz = freqHz;
            }
        }
    }
    try {
        g_cmdListGpuActivePools.emplace_back(pool);
    } catch (...) {
        return {};
    }
    return pool;
}

void DetachCmdListGpuActivePoolsOnExit() noexcept
{
    g_cmdListGpuActiveShuttingDown.store(true, std::memory_order_release);
    SrwExclusiveGuard lock(g_cmdListGpuActivePoolLock);
    for (const auto& weak : g_cmdListGpuActivePools) {
        const auto p = weak.lock();
        if (!p) continue;
        p->failed = true;
        p->mappedReadback = nullptr;
        static_cast<void>(p->readback.Detach());
        static_cast<void>(p->queryHeap.Detach());
    }
}

CommandListCoreSideState* FindSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* found = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            found = it->second.get();
        }
    }
    if (found) {
        tls.Insert(list, found, epoch);
    }
    return found;
}

CommandListCoreSideState* GetOrCreateSideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return nullptr;
    }
    const uint64_t epoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    auto& tls = GetSideStateTls();
    if (auto* cached = tls.Lookup(list, epoch)) {
        return cached;
    }
    auto& shard = GetSideStateShard(list);
    CommandListCoreSideState* result = nullptr;
    {
        SrwSharedGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            result = it->second.get();
        }
    }
    if (!result) {
        try {
            auto created = std::make_unique<CommandListCoreSideState>();
            SrwExclusiveGuard lock(shard.lock);
            auto& slot = shard.map[list];
            if (!slot) {
                slot = std::move(created);
            }
            result = slot.get();
        } catch (...) {
            return nullptr;
        }
    }
    if (result) {
        tls.Insert(list, result, epoch);
    }
    return result;
}

void DestroySideState(const ScarlettCommandList* list) noexcept
{
    if (!list) {
        return;
    }
    auto& shard = GetSideStateShard(list);
    std::unique_ptr<CommandListCoreSideState> removed;
    {
        SrwExclusiveGuard lock(shard.lock);
        const auto it = shard.map.find(list);
        if (it != shard.map.end()) {
            removed = std::move(it->second);
            shard.map.erase(it);
        }
    }
    if (removed) {
        if (auto token = removed->TakeDeferredOpenToken()) {
            if (token->CloseIfStillOpen()) {
                g_openListOptTelemetry.closedByDestroy.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        if (removed->pendingRegistered) {
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
            removed->pendingRegistered = false;
            removed->pendingBarrierCount = 0u;
        }
        g_sideStateDestroyEpoch.fetch_add(1ull, std::memory_order_acq_rel);
    }
}

void FlushPendingBarriersLocked(ScarlettCommandList* self, CommandListCoreSideState& side) noexcept
{
    const uint32_t count = side.pendingBarrierCount;
    if (count == 0u) {
        if (side.pendingRegistered) {
            side.pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
        return;
    }
    side.pendingBarrierCount = 0u;
    if (side.pendingRegistered) {
        side.pendingRegistered = false;
        g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
    }
    if (self && self->desktop && !self->closed && SUCCEEDED(self->recordingStatus)) {
        self->desktop->ResourceBarrier(count, side.pendingBarriers.data());
        if (auto* const scratch = self->indirectClampScratch.get()) {
            const bool sameGen = (scratch->RecordingGeneration() == self->recordingGeneration);
            for (uint32_t i = 0u; i < count; ++i) {
                const auto& b = side.pendingBarriers[i];
                if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                    if (b.UAV.pResource == nullptr) {
                        scratch->NoteGlobalUavBarrierEmittedForGeneration(
                            self->recordingGeneration, self->indirectClampBarrierEpoch);
                    } else if (sameGen) {
                        scratch->NoteResourceUavBarrierEmitted(b.UAV.pResource);
                    }
                }
            }
        }
    }
}

void ClearPendingBarriersDiscard(CommandListCoreSideState* side) noexcept
{
    if (side) {
        side->pendingBarrierCount = 0u;
        if (side->pendingRegistered) {
            side->pendingRegistered = false;
            g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
        }
    }
}

D3D12_RESOURCE_STATES SanitizeDesktopResourceStates(
    D3D12_RESOURCE_STATES raw, D3D12_COMMAND_LIST_TYPE listType) noexcept
{
    uint32_t mask = kValidDesktopDirectResourceStateMask;
    if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
        mask = kValidDesktopCopyResourceStateMask;
    } else if (listType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        mask = kValidDesktopComputeResourceStateMask;
    } else if (listType != D3D12_COMMAND_LIST_TYPE_DIRECT &&
               listType != D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        mask = kValidDesktopVideoResourceStateMask;
    }
    return static_cast<D3D12_RESOURCE_STATES>(static_cast<uint32_t>(raw) & mask);
}

D3D12_RESOURCE_BARRIER_FLAGS SanitizeDesktopBarrierFlags(
    D3D12_RESOURCE_BARRIER_TYPE type, D3D12_RESOURCE_BARRIER_FLAGS rawFlags) noexcept
{
    if (type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    constexpr uint32_t kValidSplitMask =
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) |
        static_cast<uint32_t>(D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
    const uint32_t masked = static_cast<uint32_t>(rawFlags) & kValidSplitMask;
    if (masked == kValidSplitMask) {
        return D3D12_RESOURCE_BARRIER_FLAG_NONE;
    }
    return static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(masked);
}

HeapTransitionClass QueryHeapTransitionClassCached(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return HeapTransitionClass::Unknown;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->heapTransitionClass != HeapTransitionClass::Uncached) {
        return meta->heapTransitionClass;
    }
    D3D12_HEAP_PROPERTIES heapProps{};
    auto cls = HeapTransitionClass::Unknown;
    if (SUCCEEDED(GetBufferBackingHeapProperties(*resource, &heapProps, nullptr))) {
        if (IsUploadHeapType(heapProps.Type)) {
            cls = HeapTransitionClass::Upload;
        } else if (heapProps.Type == D3D12_HEAP_TYPE_READBACK) {
            cls = HeapTransitionClass::Readback;
        } else {
            cls = HeapTransitionClass::Transitionable;
        }
    }
    if (meta) {
        meta->heapTransitionClass = cls;
    }
    return cls;
}

bool IsUploadOrReadbackHeapResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    const auto cls = QueryHeapTransitionClassCached(resource, side);
    return cls == HeapTransitionClass::Upload || cls == HeapTransitionClass::Readback;
}

void EnqueueNativeBarrier(
    ScarlettCommandList* self,
    CommandListCoreSideState& side,
    const D3D12_RESOURCE_BARRIER& barrier,
    bool notifyIndirectClamp) noexcept
{
    if (self && notifyIndirectClamp) {
        if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.Transition.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            self->NotifyIndirectClampBarrierOrWrite(barrier.UAV.pResource);
        } else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            self->NotifyIndirectClampBarrierOrWrite(nullptr);
        }
    }
    const D3D12_COMMAND_LIST_TYPE listType = GetCachedListTypeFromSide(self, side);
    D3D12_RESOURCE_BARRIER sanitized = barrier;
    sanitized.Flags = SanitizeDesktopBarrierFlags(sanitized.Type, sanitized.Flags);
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
        ID3D12Resource* const res = sanitized.Transition.pResource;
        if (!res || IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        sanitized.Transition.StateBefore = SanitizeDesktopResourceStates(sanitized.Transition.StateBefore, listType);
        sanitized.Transition.StateAfter = SanitizeDesktopResourceStates(sanitized.Transition.StateAfter, listType);
        if (sanitized.Transition.StateBefore == sanitized.Transition.StateAfter) {
            return;
        }
        for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
            auto& existing = side.pendingBarriers[i - 1u];
            if (!BarrierTouchesResource(existing, res)) {
                continue;
            }
            if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                existing.Transition.Subresource != sanitized.Transition.Subresource &&
                existing.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES &&
                sanitized.Transition.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) {
                // A texture range can enqueue several independent mip, slice or plane transitions.
                // Keep them in the same batch while looking for an earlier transition of this subresource.
                continue;
            }
            if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION &&
                existing.Transition.pResource == res &&
                existing.Transition.Subresource == sanitized.Transition.Subresource) {
                if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE &&
                    sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_NONE) {
                    if (existing.Transition.StateAfter == sanitized.Transition.StateBefore) {
                        if (existing.Transition.StateBefore == sanitized.Transition.StateAfter) {
                            // Exact inverse transitions (A -> B then B -> A) with no intervening work cancel out.
                            for (uint32_t j = i - 1u; j + 1u < side.pendingBarrierCount; ++j) {
                                side.pendingBarriers[j] = side.pendingBarriers[j + 1u];
                            }
                            --side.pendingBarrierCount;
                            if (side.pendingBarrierCount == 0u && side.pendingRegistered) {
                                side.pendingRegistered = false;
                                g_listsWithPendingBarriers.fetch_sub(1u, std::memory_order_relaxed);
                            }
                        } else {
                            // Chain transitions (A -> B then B -> C) into a single A -> C transition.
                            existing.Transition.StateAfter = sanitized.Transition.StateAfter;
                        }
                        return;
                    }
                    if (existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                        existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                        // Exact duplicate transition on the same subresource before flush.
                        return;
                    }
                } else if (existing.Flags == D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY &&
                           sanitized.Flags == D3D12_RESOURCE_BARRIER_FLAG_END_ONLY &&
                           existing.Transition.StateBefore == sanitized.Transition.StateBefore &&
                           existing.Transition.StateAfter == sanitized.Transition.StateAfter) {
                    // Split begin+end on the same command list with no intervening work collapses to NONE.
                    existing.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    return;
                }
            }
            // Flush overlapping transitions that cannot merge, and preserve UAV/aliasing ordering.
            FlushPendingBarriersLocked(self, side);
            break;
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
        if (listType == D3D12_COMMAND_LIST_TYPE_COPY) {
            return;
        }
        ID3D12Resource* const res = sanitized.UAV.pResource;
        if (res != nullptr && IsUploadOrReadbackHeapResource(res, &side)) {
            return;
        }
        if (res == nullptr) {
            if (side.pendingBarrierCount > 0u) {
                const auto& last = side.pendingBarriers[side.pendingBarrierCount - 1u];
                if (last.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV && last.UAV.pResource == nullptr) {
                    return;
                }
                // Flush prior non-UAV barriers so transitions take effect before a global UAV barrier.
                bool anyNonUav = false;
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    if (side.pendingBarriers[i].Type != D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                        anyNonUav = true;
                        break;
                    }
                }
                if (anyNonUav) {
                    FlushPendingBarriersLocked(self, side);
                } else {
                    // All pending barriers are per-resource UAVs; a single global UAV barrier subsumes them.
                    side.pendingBarrierCount = 0u;
                }
            }
        } else {
            for (uint32_t i = side.pendingBarrierCount; i > 0u; --i) {
                const auto& existing = side.pendingBarriers[i - 1u];
                if (existing.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                    (existing.UAV.pResource == res || existing.UAV.pResource == nullptr)) {
                    return; // Duplicate consecutive UAV barrier with no intervening work.
                }
                if (BarrierTouchesResource(existing, res)) {
                    FlushPendingBarriersLocked(self, side);
                    break;
                }
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    // Aliasing barrier: flush on any overlap or global aliasing to guarantee exact ordering.
    if (sanitized.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
        ID3D12Resource* const beforeRes = sanitized.Aliasing.pResourceBefore;
        ID3D12Resource* const afterRes = sanitized.Aliasing.pResourceAfter;
        if (side.pendingBarrierCount > 0u) {
            bool conflict = (beforeRes == nullptr || afterRes == nullptr);
            if (!conflict) {
                for (uint32_t i = 0u; i < side.pendingBarrierCount; ++i) {
                    const auto& existing = side.pendingBarriers[i];
                    if (BarrierTouchesResource(existing, beforeRes) ||
                        BarrierTouchesResource(existing, afterRes)) {
                        conflict = true;
                        break;
                    }
                }
            }
            if (conflict) {
                FlushPendingBarriersLocked(self, side);
            }
        }
        if (side.pendingBarrierCount >= CommandListCoreSideState::kMaxPendingBarriers) {
            FlushPendingBarriersLocked(self, side);
        }
        AppendPendingBarrierUnchecked(side, sanitized);
        return;
    }

    FlushPendingBarriersLocked(self, side);
    if (self && self->desktop) {
        self->desktop->ResourceBarrier(1u, &sanitized);
    }
}

bool HasClearRestoreCommonTag(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta && meta->clearRestoreCommon != 0u) {
        return meta->clearRestoreCommon == 2u;
    }
    UINT tag = 0u;
    UINT size = sizeof(tag);
    const bool marked =
        SUCCEEDED(resource->GetPrivateData(kScarlettClearRestoreCommon, &size, &tag)) &&
        size == sizeof(tag) && tag == 1u;
    if (meta) {
        meta->clearRestoreCommon = marked ? 2u : 1u;
    }
    return marked;
}

bool IsBufferResourceCached(ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    if (!resource) {
        return false;
    }
    auto* const meta = side ? side->FindVerifiedResource(resource) : nullptr;
    if (meta) {
        if (meta->isBuffer != 0u) {
            return meta->isBuffer == 2u;
        }
        if (meta->hasDesc) {
            const bool isBuf = (meta->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
            meta->isBuffer = isBuf ? 2u : 1u;
            return isBuf;
        }
    }
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    const bool isBuf = (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    if (meta) {
        meta->desc = desc;
        meta->hasDesc = true;
        meta->isBuffer = isBuf ? 2u : 1u;
    }
    return isBuf;
}

bool CanTransitionCommonCopyResource(
    ID3D12Resource* resource, CommandListCoreSideState* side) noexcept
{
    return QueryHeapTransitionClassCached(resource, side) == HeapTransitionClass::Transitionable;
}

UINT ComputeMaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept
{
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return 1u;
    }
    const UINT mips = desc.MipLevels > 0u ? static_cast<UINT>(desc.MipLevels) : 1u;
    const UINT slices = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (desc.DepthOrArraySize > 0u ? static_cast<UINT>(desc.DepthOrArraySize) : 1u);
    return mips * slices * 2u;
}

void RetainTransferResourceDedup(
    std::vector<ComPtr<ID3D12Resource>>& retained,
    ID3D12Resource* resource) noexcept
{
    if (!resource) {
        return;
    }
    const size_t n = retained.size();
    const size_t scanStart = (n > 16u) ? (n - 16u) : 0u;
    for (size_t i = n; i > scanStart; --i) {
        if (retained[i - 1u].Get() == resource) {
            return;
        }
    }
    try {
        retained.emplace_back(resource);
    } catch (...) {
    }
}

std::shared_ptr<const PredicatedBufferCopyResult> PreparePredicatedBufferCopyResult(ScarlettCommandList& self) noexcept
try
{
    ID3D12Device* device = self.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!device) {
        if (!self.desktop || FAILED(self.desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) return {};
        device = fetchedDev.Get();
        if (!device) return {};
    }
    auto result = std::make_shared<PredicatedBufferCopyResult>();
    constexpr std::array<UINT64, 2u> values{0ull, 1ull};
    std::byte* mapped = nullptr;
    bool needsUnmap = false;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(
            device, sizeof(UINT64), result->readback, result->readbackOffset) ||
        !UmaCopyStagingPool::Instance().AcquireSlice(device, sizeof(values), alignof(UINT64),
            /*allowBar=*/false, result->constants, mapped, result->constantsOffset, needsUnmap) ||
        !result->readback || !result->constants || !mapped) {
        return {};
    }
    std::memcpy(mapped, values.data(), sizeof(values));
    if (needsUnmap) {
        constexpr D3D12_RANGE written{0u, sizeof(values)};
        result->constants->Unmap(0u, &written);
    }
    return result;
} catch (const std::bad_alloc&) {
    return {};
}

bool TryQueueBufferCpuReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes,
    BufferReadbackOptions options) noexcept
{
    if (!self || self->closed || !self->desktop || !rawDest || !dstNative || copyBytes == 0ull) {
        return false;
    }
    constexpr UINT64 kMaxSmallDefaultReadbackBytes = 256ull * 1024ull;
    constexpr UINT64 kMaxForcedDefaultReadbackBytes = 512ull * 1024ull;
    constexpr UINT64 kMaxReadbackHeapPublishBytes = 64ull * 1024ull * 1024ull;
    const auto fail = [&](HRESULT hr) noexcept {
        if (options.predicatedCopy) {
            self->RecordFailure("PredicatedBufferCopyReadback", 0u, nullptr, hr, dstOffset, dstGpuOffset, copyBytes);
        }
        return false;
    };
    auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(rawDest);
    if (!dstProxy || !dstProxy->ActiveCpuAddress()) {
        return false;
    }
    D3D12_HEAP_PROPERTIES dstHeap{};
    if (FAILED(GetBufferBackingHeapProperties(*dstNative, &dstHeap, nullptr))) {
        return false;
    }
    const bool isReadbackHeap = (dstHeap.Type == D3D12_HEAP_TYPE_READBACK);
    const bool isSmallDefault =
        (dstHeap.Type == D3D12_HEAP_TYPE_DEFAULT || dstHeap.Type == D3D12_HEAP_TYPE_CUSTOM) &&
        (copyBytes <= kMaxSmallDefaultReadbackBytes ||
         (options.forceSmallDefault && copyBytes <= kMaxForcedDefaultReadbackBytes));
    if (!options.stagedUpload && !isReadbackHeap && !isSmallDefault) {
        if (copyBytes >= (1024ull * 1024ull)) {
            pc_compat::NotePlacedBufferReadbackRejectedTooLarge();
        }
        return false;
    }
    if ((!options.stagedUpload && copyBytes > kMaxReadbackHeapPublishBytes) ||
        copyBytes > static_cast<UINT64>((std::numeric_limits<UINT>::max)())) {
        return false;
    }
    const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
    if (dstOffset > cpuBytes || copyBytes > cpuBytes - dstOffset) {
        return false;
    }
    const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
    if (!IsScarlettUmaRangeAccessible(rawDstAddr, dstOffset, copyBytes, /*needWrite=*/true)) {
        return false;
    }
    CommandListCoreSideState* const activeSide = side ? side : GetOrCreateSideState(self);
    if (!activeSide) {
        return fail(E_OUTOFMEMORY);
    }

    pc_compat::PlacedBufferReadback rb{};
    rb.source = dstNative;
    rb.destination = dstNative;
    rb.titleBuffer = dstProxy;
    rb.titleBacking = dstProxy->ActiveCpuAddress();
    rb.destinationOffset = dstOffset;
    rb.titlePitch = static_cast<UINT>(copyBytes);
    rb.rowBytes = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Format = DXGI_FORMAT_UNKNOWN;
    rb.hostFootprint.Footprint.Width = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Height = 1u;
    rb.hostFootprint.Footprint.Depth = 1u;
    rb.hostFootprint.Footprint.RowPitch = static_cast<UINT>(copyBytes);

    const bool needsPayloadCopy = !options.stagedUpload && !isReadbackHeap;
    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (needsPayloadCopy && !device) {
        const HRESULT hr = self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf()));
        if (FAILED(hr)) return fail(hr);
        device = fetchedDev.Get();
        if (!device) return fail(E_POINTER);
    }
    if (options.stagedUpload) {
        rb.readback = options.stagedUpload;
        rb.hostFootprint.Offset = options.stagedUploadOffset;
    } else if (isReadbackHeap) {
        rb.readback = dstNative;
        rb.hostFootprint.Offset = dstGpuOffset;
    } else {
        ComPtr<ID3D12Resource> stagingRb;
        UINT64 stagingOffset = 0ull;
        if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, copyBytes, stagingRb, stagingOffset) || !stagingRb) {
            return fail(E_OUTOFMEMORY);
        }
        rb.readback = std::move(stagingRb);
        rb.hostFootprint.Offset = stagingOffset;
    }

    if (!rb.CaptureMappingGeneration()) return fail(HRESULT_FROM_WIN32(ERROR_RETRY));
    if (rb.destination) {
        rb.destinationWriteEpoch =
            pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(rb.destination.Get());
    }
    try {
        if (options.predicatedCopy) {
            rb.predicatedCopy = options.predicateResult ? options.predicateResult : PreparePredicatedBufferCopyResult(*self);
            if (!rb.predicatedCopy) return fail(E_OUTOFMEMORY);
        }
        activeSide->placedBufferReadbacks.push_back(std::move(rb));
    } catch (const std::bad_alloc&) {
        return fail(E_OUTOFMEMORY);
    }
    // Retain staging before recording a command that references it.
    // A failed allocation/capture must not leave a dangling GPU copy.
    const auto& recorded = activeSide->placedBufferReadbacks.back();
    if (needsPayloadCopy) {
        CommonCopyBarrierContext barrierCtx{};
        barrierCtx.AddTransition(dstNative, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE, activeSide,
                                 self->computeRecording.UmaPoolStateBeforeCopy(dstNative));
        CommonCopyBarrierContext::PreSync(self->desktop.Get(), dstNative, true, &barrierCtx);
        self->desktop->CopyBufferRegion(
            recorded.readback.Get(), recorded.hostFootprint.Offset, dstNative, dstGpuOffset, copyBytes);
        barrierCtx.Restore(self->desktop.Get());
    }
    if (recorded.predicatedCopy && !options.predicateResult) recorded.predicatedCopy->RecordExecuted(*self->desktop.Get());
    pc_compat::NotePlacedBufferReadbackQueued();
    return true;
}

bool TryStageUploadQueryResolveReadback(
    ScarlettCommandList* self,
    CommandListCoreSideState* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 copyBytes,
    ComPtr<ID3D12Resource>& outStagingRb,
    UINT64& outStagingOffset) noexcept
{
    outStagingRb.Reset();
    outStagingOffset = 0ull;
    if (!self || self->closed || !self->desktop || !rawDest || !dstNative || copyBytes == 0ull) {
        return false;
    }
    constexpr UINT64 kMaxUploadQueryReadbackBytes = 64ull * 1024ull * 1024ull;
    if (copyBytes > kMaxUploadQueryReadbackBytes ||
        copyBytes > static_cast<UINT64>((std::numeric_limits<UINT>::max)())) {
        return false;
    }
    auto* const dstProxy = pc_compat::ScarlettResource::TryFromResource(rawDest);
    if (!dstProxy || !dstProxy->ActiveCpuAddress()) {
        return false;
    }
    const UINT64 cpuBytes = dstProxy->ActiveCpuBytes();
    if (dstOffset > cpuBytes || copyBytes > cpuBytes - dstOffset) {
        return false;
    }
    const UINT64 rawDstAddr = static_cast<UINT64>(reinterpret_cast<UINT_PTR>(dstProxy->ActiveCpuAddress()));
    if (!IsScarlettUmaRangeAccessible(rawDstAddr, dstOffset, copyBytes, /*needWrite=*/true)) {
        return false;
    }
    CommandListCoreSideState* const activeSide = side ? side : GetOrCreateSideState(self);
    if (!activeSide) {
        return false;
    }

    ID3D12Device* device = self->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> fetchedDev;
    if (!device && SUCCEEDED(self->desktop->GetDevice(IID_PPV_ARGS(fetchedDev.GetAddressOf())))) {
        device = fetchedDev.Get();
    }
    if (!device) {
        return false;
    }

    ComPtr<ID3D12Resource> stagingRb;
    UINT64 stagingOffset = 0ull;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, copyBytes, stagingRb, stagingOffset) ||
        !stagingRb || (stagingOffset % 8ull) != 0ull) {
        return false;
    }

    pc_compat::PlacedBufferReadback rb{};
    rb.source = stagingRb;
    rb.destination = dstNative;
    rb.readback = stagingRb;
    rb.titleBuffer = dstProxy;
    rb.titleBacking = dstProxy->ActiveCpuAddress();
    rb.destinationOffset = dstOffset;
    rb.titlePitch = static_cast<UINT>(copyBytes);
    rb.rowBytes = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Offset = stagingOffset;
    rb.hostFootprint.Footprint.Format = DXGI_FORMAT_UNKNOWN;
    rb.hostFootprint.Footprint.Width = static_cast<UINT>(copyBytes);
    rb.hostFootprint.Footprint.Height = 1u;
    rb.hostFootprint.Footprint.Depth = 1u;
    rb.hostFootprint.Footprint.RowPitch = static_cast<UINT>(copyBytes);
    rb.notifyUmaDirtyOnPublish = true;

    if (!rb.CaptureMappingGeneration()) {
        return false;
    }
    try {
        activeSide->placedBufferReadbacks.push_back(std::move(rb));
    } catch (const std::bad_alloc&) {
        return false;
    }
    outStagingRb = std::move(stagingRb);
    outStagingOffset = stagingOffset;
    pc_compat::NotePlacedBufferReadbackQueued();
    return true;
}

} // namespace cmdlist_core_detail

namespace {

constexpr UINT kMaxPostDispatchTargetedUavBarriers = 32u;

__declspec(noinline) void RecordPostDispatchUavBarriers(
    ID3D12GraphicsCommandList& desktop, std::span<ID3D12Resource* const> resources) noexcept
{
    D3D12_RESOURCE_BARRIER barriers[kMaxPostDispatchTargetedUavBarriers];
    for (size_t i = 0u; i < resources.size(); ++i) {
        barriers[i] = {};
        barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[i].UAV.pResource = resources[i];
    }
    desktop.ResourceBarrier(static_cast<UINT>(resources.size()), barriers);
}

} // namespace

void ScarlettCommandList::EnqueuePostDispatchUavBarriers(
    std::span<ID3D12Resource* const> resources, bool needsGlobal, bool defer) noexcept
{
    ID3D12Resource* const global = nullptr;
    if (needsGlobal || resources.size() > kMaxPostDispatchTargetedUavBarriers) {
        // The existing global fallback covers the entire dispatch, including unknown UAVs.
        resources = std::span(&global, 1u);
    }
    if (resources.empty()) {
        return;
    }
    // An exposed native list can be used without passing through the wrapper.
    if (auto* side = (defer && !externalNativeUnwrapActive) ? GetOrCreateSideState(this) : nullptr) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        for (auto* resource : resources) {
            barrier.UAV.pResource = resource;
            // The dispatch already reports which live clamp inputs it may write.
            EnqueueNativeBarrier(this, *side, barrier, /*notifyIndirectClamp=*/false);
        }
        return;
    }
    FlushPendingBarriersIfAny(this);
    RecordPostDispatchUavBarriers(*desktop.Get(), resources);
    if (auto* const scratch = indirectClampScratch.get()) {
        const bool sameGen = (scratch->RecordingGeneration() == recordingGeneration);
        for (auto* resource : resources) {
            if (resource == nullptr) {
                scratch->NoteGlobalUavBarrierEmittedForGeneration(
                    recordingGeneration, indirectClampBarrierEpoch);
            } else if (sameGen) {
                scratch->NoteResourceUavBarrierEmitted(resource);
            }
        }
    }
}

void ScarlettCommandList::RestoreTextureStates() noexcept
{
    if (desktop && textureStates.HasTrackedResources()) {
        FlushPendingBarriersIfAny(this);
        textureStates.Restore(*desktop.Get());
    }
}

size_t BeginSmallSlotMemoryReadback(ScarlettCommandList* list, UINT64 titleAddress) noexcept
try
{
    constexpr UINT64 kMaxSmallWriteback = 256ull * 1024ull;
    constexpr UINT64 kLargeBufferSliceBytes = 4096ull;
    if (!list || !list->desktop || !list->resourceRegistry || !list->translatedPageDirectory) return SIZE_MAX;
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    pc_compat::ScarlettResourceAddressRegistry::ResolveOptions options{};
    options.preferredDimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    if (!list->resourceRegistry->ResolveAny(titleAddress, resolved, options) || !resolved.native || !resolved.proxy) return SIZE_MAX;
    auto* proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
    if (!proxy || !proxy->ActiveCpuAddress() || proxy->ScarlettDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        proxy->TitleAddress() != resolved.baseAddress) return SIZE_MAX;
    const UINT64 width = proxy->ScarlettDesc().Width;
    if (!width || (width & 3ull) || titleAddress < resolved.baseAddress ||
        titleAddress - resolved.baseAddress >= width || width > proxy->ActiveCpuBytes() ||
        width > resolved.backingBytes || width > resolved.desc.Width) return SIZE_MAX;
    const UINT64 relOffset = titleAddress - resolved.baseAddress;
    UINT64 sliceOffset = 0ull;
    UINT64 sliceBytes = width;
    if (width > kMaxSmallWriteback) {
        sliceOffset = relOffset & ~(kLargeBufferSliceBytes - 1ull);
        const UINT64 sliceEnd = (std::min)(width, sliceOffset + kLargeBufferSliceBytes);
        sliceBytes = (sliceEnd - sliceOffset) & ~3ull;
        if (sliceBytes == 0ull) return SIZE_MAX;
    }
    if (!list->translatedPageDirectory->IsWritableTitleBufferRange(
            resolved.baseAddress + sliceOffset, sliceBytes, resolved.native.Get(), sliceOffset)) return SIZE_MAX;
    D3D12_HEAP_PROPERTIES heap{};
    if (FAILED(GetBufferBackingHeapProperties(*resolved.native.Get(), &heap, nullptr)) ||
        (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) return SIZE_MAX;
    const auto fastProbe = ProbeFastXMemRegionForReadback(resolved.baseAddress + sliceOffset, sliceBytes);
    if (!fastProbe.confirmedCommittedWritable) {
        const auto backing = reinterpret_cast<UINT_PTR>(proxy->ActiveCpuAddress());
        if (!IsScarlettUmaRangeAccessible(backing, sliceOffset, sliceBytes, true)) return SIZE_MAX;
    }
    auto* side = GetOrCreateSideState(list);
    if (!side) return SIZE_MAX;
    ID3D12Device* device = list->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;
    if (!device && SUCCEEDED(list->desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) device = holdDevice.Get();
    ComPtr<ID3D12Resource> staging;
    UINT64 slabOffset = 0ull;
    if (!SmallReadbackStagingPool::Instance().AcquireSlice(device, 2ull * sliceBytes, staging, slabOffset)) return SIZE_MAX;
    pc_compat::PlacedBufferReadback rb{};
    rb.source = resolved.native;
    rb.destination = resolved.native;
    rb.titleBuffer = resolved.proxy;
    rb.titleBacking = proxy->ActiveCpuAddress();
    rb.destinationOffset = sliceOffset;
    rb.readback = std::move(staging);
    rb.rowBytes = rb.titlePitch = static_cast<UINT>(sliceBytes);
    rb.hostFootprint = {slabOffset + sliceBytes, {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(sliceBytes), 1u, 1u, static_cast<UINT>(sliceBytes)}};
    rb.compareBeforeOffset = slabOffset;
    rb.urgentSyncPublish = true;
    rb.notifyUmaDirtyOnPublish = true;
    if (!rb.CaptureMappingGeneration()) return SIZE_MAX;
    const size_t index = side->placedBufferReadbacks.size();
    side->placedBufferReadbacks.push_back(std::move(rb));
    const auto& record = side->placedBufferReadbacks.back();
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, side, list->computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), record.source.Get(), true, &barriers);
    list->desktop->CopyBufferRegion(
        record.readback.Get(), record.compareBeforeOffset, record.source.Get(), record.destinationOffset, sliceBytes);
    barriers.Restore(list->desktop.Get());
    return index;
}
catch (...) { return SIZE_MAX; }

void FinishSmallSlotMemoryReadback(ScarlettCommandList* list, size_t index) noexcept
{
    if (!list || index == SIZE_MAX) return;
    auto* side = FindSideState(list);
    if (!side || index >= side->placedBufferReadbacks.size()) return;
    const auto& record = side->placedBufferReadbacks[index];
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, side, list->computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list->desktop.Get(), record.source.Get(), true, &barriers);
    list->desktop->CopyBufferRegion(record.readback.Get(), record.hostFootprint.Offset,
        record.source.Get(), record.destinationOffset, record.rowBytes);
    barriers.Restore(list->desktop.Get());
    pc_compat::NotePlacedBufferReadbackQueued();
}

namespace {

bool IsNativeResourceInPlaceTagged(ID3D12Resource* native) noexcept
{
    if (!native) {
        return false;
    }
    UINT32 tag = 0u;
    UINT bytes = sizeof(tag);
    return SUCCEEDED(native->GetPrivateData(kScarlettInPlaceBufferGuid, &bytes, &tag)) &&
           bytes == sizeof(tag) &&
           tag == kScarlettInPlaceBufferTag;
}

struct SelectiveUavProfCounters {
    std::atomic<UINT64> prepTicks{0ull};
    StripedAtomicU64<16u> boundedTicks{}, boundedCalls{};
    StripedAtomicU64<16u> boundedMetadataTicks{}, boundedMetadataCalls{};
    StripedAtomicU64<16u> boundedCoverageTicks{}, boundedCoverageCalls{};
    StripedAtomicU64<16u> boundedProbeTicks{}, boundedProbeCalls{};
    StripedAtomicU64<16u> boundedAliasTicks{}, boundedAliasCalls{};
    StripedAtomicU64<16u> boundedValidateTicks{}, boundedValidateCalls{};
    StripedAtomicU64<16u> boundedStageRecordTicks{}, boundedStageRecordCalls{};
    std::atomic<UINT64> aliasPlanTicks{0ull};
    std::atomic<UINT64> aliasPlanQueryTicks{0ull};
    std::atomic<UINT64> aliasPlanResolveTicks{0ull};
    std::atomic<UINT64> aliasPlanSnapshotTicks{0ull};
    std::atomic<UINT64> aliasCopyTicks{0ull};
    std::atomic<UINT64> metaTicks{0ull};
    std::atomic<UINT64> accessTicks{0ull};
    std::atomic<UINT64> captureTicks{0ull};
    std::atomic<UINT64> stageTicks{0ull};
    std::atomic<UINT64> recordTicks{0ull};
    std::atomic<UINT64> queued{0ull};
    std::atomic<UINT64> tplHit{0ull};
    std::atomic<UINT64> fastConfirm{0ull};
    std::atomic<UINT64> gpuOptSkip{0ull};
    std::atomic<UINT64> accFail{0ull};
    std::atomic<UINT64> capFail{0ull};
    std::atomic<UINT64> budgetSkip{0ull};
    std::atomic<UINT64> aliasCopies{0ull};
    std::atomic<UINT64> aliasCopyBytes{0ull};
    std::atomic<UINT64> aliasCopyGroups{0ull};
    std::atomic<UINT64> aliasPlanRetries{0ull};
    std::atomic<UINT64> aliasPlanSnapshots{0ull};
    StripedAtomicU64<16u> aliasPlanBoundedNoAliasHits{};
};

SelectiveUavProfCounters g_selectiveUavProf{};

inline UINT64 QueryUavProfQpc() noexcept
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<UINT64>(li.QuadPart);
}

struct AliasPropagationTimer {
    std::atomic<UINT64>& ticks;
    const UINT64 start = IsPhaseProfileEnabledFast() ? QueryUavProfQpc() : 0ull;

    ~AliasPropagationTimer() noexcept {
        if (start == 0ull) return;
        const UINT64 end = QueryUavProfQpc();
        if (end > start) ticks.fetch_add(end - start, std::memory_order_relaxed);
    }
};

bool IsXMemRangeUnmappedPlaceholder(UINT64 titleVa, UINT64 bytes) noexcept
{
    if (titleVa < 0x10000ull || bytes == 0ull || bytes > UINTPTR_MAX - titleVa) {
        return false;
    }
    const auto api = pc_compat::mapped_identity::Resolve();
    if (!api.queryUmaRange) {
        return false;
    }
    UINT64 cpuVa = 0ull;
    return api.queryUmaRange(titleVa, static_cast<SIZE_T>(bytes), &cpuVa) == MEM_RESERVE;
}

// A published generation can remain unchanged while a batch replaces its
// mappings. Treat it as a cache key only when XMem also certifies stability.
std::optional<UINT64> TryGetStableAliasMappingGeneration() noexcept
{
    UINT64 generation = 0ull;
    if (pc_compat::mapped_identity::TryGetStableMappingGeneration(generation)) return generation;
    if (!GetModuleHandleW(L"xmem.dll")) return 0ull;
    return std::nullopt;
}

// Physical intersections depend on the exact title interval and stable XMem
// generation. Registry changes still require resolving those spans again.
struct BufferAliasScratch {
    struct Observation {
        UINT64 titleBase = 0ull;
        UINT64 bytes = 0ull;
        UINT64 generation = 0ull;
        std::vector<XMemCompatPhysicalAliasSpan> spans;
    };
    static constexpr size_t kObservationSlots = 32u;
    static constexpr size_t kMaxCachedSpans = 256u;

    std::array<Observation, kObservationSlots> observations{};
    std::vector<XMemCompatPhysicalAliasSpan> spans;
    UINT32 count = 0u;
    std::span<const XMemCompatPhysicalAliasSpan> observed{};

    HRESULT Capture(UINT64 titleBase, UINT64 bytes, UINT64 expectedMappingGeneration) noexcept
    {
        observed = {};
        // The caller brackets observation use with stability checks. A locked
        // snapshot during an active mapping batch uses its own batch query.
        const size_t key = static_cast<size_t>((titleBase >> 12u) ^ (titleBase >> 19u) ^ bytes ^ (bytes >> 12u));
        auto& entry = observations[key % kObservationSlots];
        if (expectedMappingGeneration != 0ull && entry.generation == expectedMappingGeneration &&
            entry.titleBase == titleBase && entry.bytes == bytes) {
            observed = entry.spans;
            return S_OK;
        }

        const HRESULT hr = CaptureUncached(titleBase, bytes, expectedMappingGeneration);
        if (FAILED(hr)) return hr;
        observed = {spans.data(), count};
        if (expectedMappingGeneration != 0ull && count <= kMaxCachedSpans) {
            // Skip caching if storage cannot be allocated. The observation is
            // already available in the query scratch buffer.
            entry.generation = 0ull;
            try {
                entry.spans.assign(observed.begin(), observed.end());
                entry.titleBase = titleBase;
                entry.bytes = bytes;
                entry.generation = expectedMappingGeneration;
            } catch (...) {}
        }
        return S_OK;
    }

    HRESULT CaptureUncached(UINT64 titleBase, UINT64 bytes, UINT64 expectedMappingGeneration) noexcept
    try
    {
        count = 0u;
        if (expectedMappingGeneration == 0ull) {
            if (!GetModuleHandleW(L"xmem.dll")) {
                return S_OK;
            }
            return pc_compat::mapped_identity::MappingGeneration() != 0ull
                ? HRESULT_FROM_WIN32(ERROR_RETRY) : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        }
        using QueryFn = decltype(&XMemCompatQueryPhysicalAliases);
        static std::atomic<QueryFn> cachedQuery{nullptr};
        auto query = cachedQuery.load(std::memory_order_acquire);
        if (!query) {
            const auto module = GetModuleHandleW(L"xmem.dll");
            if (!module) {
                return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
            }
            query = reinterpret_cast<QueryFn>(
                GetProcAddress(module, "XMemCompatQueryPhysicalAliases"));
            if (!query) {
                return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            }
            cachedQuery.store(query, std::memory_order_release);
        }

        UINT64 observedGeneration = 0ull;
        UINT32 observedCount = 0u;
        const auto capture = [&]() {
            return query(titleBase, static_cast<SIZE_T>(bytes), spans.data(),
                         static_cast<UINT32>(spans.size()), &observedCount, &observedGeneration) != FALSE;
        };
        bool captured = capture();
        if (!captured && observedGeneration == expectedMappingGeneration && observedCount > spans.size()) {
            spans.resize(observedCount);
            captured = capture();
        }
        if (observedGeneration != 0ull && observedGeneration != expectedMappingGeneration) {
            return HRESULT_FROM_WIN32(ERROR_RETRY);
        }
        if (!captured || observedGeneration == 0ull || observedCount > spans.size()) {
            return E_FAIL;
        }

        const auto end = spans.begin() + observedCount;
        for (auto span = spans.begin(); span != end; ++span) {
            if (span->sourceOffset >= bytes || span->bytes == 0ull ||
                span->bytes > bytes - span->sourceOffset || span->aliasVa < 0x10000ull ||
                span->bytes > UINT64_MAX - span->aliasVa) {
                return E_UNEXPECTED;
            }
        }

        count = observedCount;
        return S_OK;
    }
    catch (...) {
        return E_OUTOFMEMORY;
    }

    std::span<const XMemCompatPhysicalAliasSpan> ObservedSpans() const noexcept
    {
        return observed;
    }
};

// Unified 64-shard cross-thread eligibility + readback capture-template cache (zero COM refs).
// Replaces separate per-thread metadata and template caches so parallel recording threads share
// a single XMem probe and CaptureMappingGeneration per buffer per mapping generation, eliminating
// redundant xmem mappingLock / VirtualQuery stalls across worker threads.
class SharedSelectiveUavReadbackCache final {
public:
    static constexpr size_t kShards = 64u;
    static constexpr size_t kSetsPerShard = 32u;
    static constexpr size_t kWays = 4u;

    static constexpr uint8_t kStatusNone = 0u;
    static constexpr uint8_t kRejectPermanent = 1u;
    static constexpr uint8_t kRejectNeedsAlias = 2u;
    static constexpr uint8_t kRejectUnmappedForMapGen = 3u;
    static constexpr uint8_t kRejectCaptureFailForMapGen = 4u;
    static constexpr uint8_t kEligibleGeneral = 5u;
    static constexpr uint8_t kEligibleXmemFullWritable = 6u;
    static constexpr uint8_t kEligibleXmemConfirmed = 7u;

    // Immutable per-(native, token) XMem region properties preserved across unrelated
    // Pool B streaming xmemMapGen bumps so recording threads avoid re-acquiring
    // xmem state.mappingLock inside XMemCompatQueryRegionMetadata.
    struct StaticMeta {
        bool valid = false;
        bool isPrivateCommitted = false;
        bool isNonStreaming = false;
        bool isSmallWcOrCoherent = false;
        bool isGpuOptimalNonCoherent = false;
        bool gpuOptimalFromReservation = false;
        bool fullRangeGpuWritable = false;
        bool confirmedWithoutRemapCheck = false;
    };

    struct LookupResult {
        uint8_t status = kStatusNone;
        StaticMeta staticMeta{};
        bool hasTemplate = false;
        const void* templateBacking = nullptr;
        UINT64 templateWidth = 0ull;
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

    static SharedSelectiveUavReadbackCache& Instance() noexcept
    {
        static auto* s_instance = new SharedSelectiveUavReadbackCache();
        return *s_instance;
    }

    LookupResult Lookup(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 expectedWidth,
        UINT64 bufMutEpoch,
        UINT64 curXmemMapGen) noexcept
    {
        LookupResult out{};
        if (!native || token == 0ull) {
            return out;
        }
        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwSharedGuard lock(shard.lock);
        const auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.native != native || e.token != token ||
                e.baseAddress != baseAddress || e.backingBytes != backingBytes ||
                (e.status == kStatusNone && !e.staticMeta.valid)) {
                continue;
            }
            out.staticMeta = e.staticMeta;
            bool statusValid = false;
            switch (e.status) {
            case kRejectPermanent:
                statusValid = true;
                break;
            case kRejectNeedsAlias:
                statusValid = (e.bufMutEpoch == bufMutEpoch) &&
                    e.metaXmemMapGen == curXmemMapGen;
                break;
            case kRejectUnmappedForMapGen:
            case kRejectCaptureFailForMapGen:
                statusValid = (curXmemMapGen != 0ull && e.metaXmemMapGen == curXmemMapGen);
                break;
            case kEligibleXmemFullWritable:
            case kEligibleXmemConfirmed:
                statusValid = e.staticMeta.isPrivateCommitted ||
                    (curXmemMapGen != 0ull && e.metaXmemMapGen == curXmemMapGen);
                break;
            case kEligibleGeneral:
                statusValid = e.staticMeta.isPrivateCommitted ||
                    curXmemMapGen == 0ull || e.metaXmemMapGen == curXmemMapGen;
                break;
            default:
                statusValid = false;
                break;
            }
            if (!statusValid) {
                return out;
            }
            out.status = e.status;
            const bool templateGenOk =
                e.staticMeta.isPrivateCommitted ||
                (curXmemMapGen != 0ull && e.templateXmemMapGen == curXmemMapGen);
            if (e.hasTemplate &&
                templateGenOk &&
                e.templateWidth == expectedWidth &&
                e.sliceEnd > e.sliceBegin) {
                out.hasTemplate = true;
                out.templateBacking = e.templateBacking;
                out.templateWidth = e.templateWidth;
                out.sliceBegin = e.sliceBegin;
                out.sliceEnd = e.sliceEnd;
                out.templateRb = e.templateRb;
            }
            return out;
        }
        return out;
    }

    void StoreStatus(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 bufMutEpoch,
        UINT64 metaXmemMapGen,
        uint8_t status,
        const StaticMeta* staticMeta = nullptr) noexcept
    {
        if (!native || token == 0ull || (status == kStatusNone && (!staticMeta || !staticMeta->valid))) {
            return;
        }
        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token) {
                auto& dst = ways[w];
                const bool isPrivate = (staticMeta && staticMeta->valid)
                    ? staticMeta->isPrivateCommitted
                    : dst.staticMeta.isPrivateCommitted;
                const bool keepTemplate =
                    dst.hasTemplate &&
                    dst.baseAddress == baseAddress &&
                    dst.backingBytes == backingBytes &&
                    (isPrivate || (dst.templateXmemMapGen == metaXmemMapGen && metaXmemMapGen != 0ull)) &&
                    (status == kEligibleGeneral ||
                     status == kEligibleXmemFullWritable ||
                     status == kEligibleXmemConfirmed);
                dst.baseAddress = baseAddress;
                dst.backingBytes = backingBytes;
                dst.bufMutEpoch = bufMutEpoch;
                dst.metaXmemMapGen = metaXmemMapGen;
                if (status != kStatusNone) {
                    dst.status = status;
                }
                if (staticMeta && staticMeta->valid) {
                    dst.staticMeta = *staticMeta;
                }
                if (!keepTemplate) {
                    dst.hasTemplate = false;
                    dst.templateBacking = nullptr;
                    dst.templateWidth = 0ull;
                    dst.sliceBegin = 0ull;
                    dst.sliceEnd = 0ull;
                    dst.templateXmemMapGen = 0ull;
                    dst.templateRb = {};
                }
                return;
            }
        }
        const size_t victim = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        Entry entry{};
        entry.native = native;
        entry.token = token;
        entry.baseAddress = baseAddress;
        entry.backingBytes = backingBytes;
        entry.bufMutEpoch = bufMutEpoch;
        entry.metaXmemMapGen = metaXmemMapGen;
        entry.status = status;
        if (staticMeta && staticMeta->valid) {
            entry.staticMeta = *staticMeta;
        }
        ways[victim] = std::move(entry);
    }

    void StoreTemplate(
        const ID3D12Resource* native,
        UINT64 token,
        UINT64 baseAddress,
        UINT64 backingBytes,
        UINT64 bufMutEpoch,
        uint8_t status,
        const StaticMeta& staticMeta,
        const void* titleBacking,
        UINT64 width,
        UINT64 sliceBegin,
        UINT64 sliceEnd,
        UINT64 xmemMapGen,
        const pc_compat::PlacedBufferReadback& capturedRb) noexcept
    {
        if (!native || token == 0ull || !titleBacking || width == 0ull ||
            sliceEnd <= sliceBegin || (xmemMapGen == 0ull && !staticMeta.isPrivateCommitted)) {
            return;
        }
        // Strip every COM ref and external lease before storing in the shared cache.
        pc_compat::PlacedBufferReadback cleanCopy = capturedRb;
        cleanCopy.source.Reset();
        cleanCopy.destination.Reset();
        cleanCopy.readback.Reset();
        cleanCopy.scratch.Reset();
        cleanCopy.titleBuffer.Reset();
        cleanCopy.rawArenaLease.reset();

        const uint64_t h = HashKey(native, token);
        auto& shard = shards_[static_cast<size_t>(h >> 58u) & (kShards - 1u)];
        const size_t setIdx = static_cast<size_t>(h >> 53u) & (kSetsPerShard - 1u);

        SrwExclusiveGuard lock(shard.lock);
        auto& ways = shard.sets[setIdx];
        size_t targetWay = SIZE_MAX;
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].native == native && ways[w].token == token) {
                targetWay = w;
                break;
            }
        }
        if (targetWay == SIZE_MAX) {
            targetWay = static_cast<size_t>(shard.nextWay[setIdx]++ & (kWays - 1u));
        }
        auto& dst = ways[targetWay];
        dst.native = native;
        dst.token = token;
        dst.baseAddress = baseAddress;
        dst.backingBytes = backingBytes;
        dst.bufMutEpoch = bufMutEpoch;
        dst.metaXmemMapGen = xmemMapGen;
        dst.status = status;
        if (staticMeta.valid) {
            dst.staticMeta = staticMeta;
        }
        dst.hasTemplate = true;
        dst.templateBacking = titleBacking;
        dst.templateWidth = width;
        dst.sliceBegin = sliceBegin;
        dst.sliceEnd = sliceEnd;
        dst.templateXmemMapGen = xmemMapGen;
        dst.templateRb = std::move(cleanCopy);
    }

private:
    struct Entry {
        const ID3D12Resource* native = nullptr;
        UINT64 token = 0ull;
        UINT64 baseAddress = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 metaXmemMapGen = 0ull;
        uint8_t status = kStatusNone;
        StaticMeta staticMeta{};
        bool hasTemplate = false;
        const void* templateBacking = nullptr;
        UINT64 templateWidth = 0ull;
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = 0ull;
        UINT64 templateXmemMapGen = 0ull;
        pc_compat::PlacedBufferReadback templateRb{};
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional cache-line padding per shard
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::array<std::array<Entry, kWays>, kSetsPerShard> sets{};
        std::array<uint8_t, kSetsPerShard> nextWay{};
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static uint64_t HashKey(const ID3D12Resource* native, UINT64 token) noexcept
    {
        return (reinterpret_cast<uintptr_t>(native) * 11400714819323198485ull) ^
               (token * 14029467366897019727ull);
    }

    std::array<Shard, kShards> shards_{};
};

struct BufferAliasTarget {
    pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
    UINT64 srcOff = 0ull;
    UINT64 dstOff = 0ull;
    UINT64 ovBytes = 0ull;
};

struct AliasWriteWindow {
    UINT64 begin = UINT64_MAX;
    UINT64 end = 0ull;

    bool Empty() const noexcept { return begin >= end; }
    bool Covers(UINT64 base, UINT64 width) const noexcept { return begin <= base && end >= base + width; }
    AliasWriteWindow ClipTo(UINT64 base, UINT64 width) const noexcept {
        return {(std::max)(begin, base), (std::min)(end, base + width)};
    }
};

UINT64 BufferAliasBackingWidth(UINT64 backingBytes, UINT64 nativeBaseOffset, UINT64 nativeWidth) noexcept
{
    return nativeBaseOffset < nativeWidth ? (std::min)(backingBytes, nativeWidth - nativeBaseOffset) : 0ull;
}

AliasWriteWindow GetAliasWriteWindow(
    std::span<const ComputeBufferAliasWriter> writers, const ID3D12Resource* source) noexcept
{
    // The enclosing range limits lookups. Each writer's original bounds
    // still control the copies and conflict checks after lookup.
    AliasWriteWindow window{};
    for (const auto& writer : writers) {
        if (writer.resource != source || writer.begin >= writer.end) continue;
        if (writer.end == UINT64_MAX) return {0ull, UINT64_MAX};
        window.begin = (std::min)(window.begin, writer.begin);
        window.end = (std::max)(window.end, writer.end);
    }
    return window;
}

using BufferAliasReadView = pc_compat::ScarlettResourceAddressRegistry::BufferAliasReadView;

// Combine only proven physical intersections with the registrations that cover
// each VA. A scoped registry reader supplies the same operation on the slow path.
HRESULT ResolveBufferAliasTargets(
    const pc_compat::ScarlettResourceAddressRegistry& registry, const BufferAliasReadView* view,
    UINT64 titleStart, AliasWriteWindow window,
    const ID3D12Resource* excludeNative,
    std::span<const XMemCompatPhysicalAliasSpan> spans,
    std::vector<BufferAliasTarget>& targets) noexcept
try
{
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanResolveTicks);
    std::vector<pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry> aliases;
    const auto collect = [&](UINT64 srcOff, UINT64 aliasVa, UINT64 bytes, const ID3D12Resource* excluded) -> HRESULT {
        aliases.clear();
        const HRESULT hr = view ? view->CollectOverlappingBufferAliases(aliasVa, bytes, excluded, aliases)
            : registry.CollectOverlappingBufferAliases(aliasVa, bytes, excluded, aliases);
        if (FAILED(hr)) return hr;
        for (auto& entry : aliases) {
            if (!entry.native) {
                continue;
            }
            if (entry.desc.Width == 0ull) {
                entry.desc = entry.native->GetDesc();
            }
            if (entry.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                (entry.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u) {
                continue;
            }
            const UINT64 dstBytes = BufferAliasBackingWidth(entry.backingBytes, entry.nativeBaseOffset, entry.desc.Width);
            if (dstBytes == 0ull || dstBytes > UINT64_MAX - entry.baseAddress) {
                continue;
            }
            const UINT64 begin = (std::max)(aliasVa, entry.baseAddress);
            const UINT64 end = (std::min)(aliasVa + bytes, entry.baseAddress + dstBytes);
            if (begin < end) {
                const UINT64 dstOff = entry.nativeBaseOffset + (begin - entry.baseAddress);
                targets.push_back(BufferAliasTarget{
                    std::move(entry), srcOff + (begin - aliasVa), dstOff, end - begin});
            }
        }
        return S_OK;
    };
    HRESULT hr = collect(window.begin, titleStart, window.end - window.begin, excludeNative);
    if (FAILED(hr)) return hr;
    for (const auto& span : spans) {
        // A single title interval may contain the same PFN at a second offset.
        // Include that binding and let the native offset check resolve it.
        hr = collect(window.begin + span.sourceOffset, span.aliasVa, span.bytes, nullptr);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}
catch (...) {
    return E_OUTOFMEMORY;
}

void MergeEquivalentBufferAliasTargets(std::vector<BufferAliasTarget>& targets) noexcept
{
    const auto relation = [](const BufferAliasTarget& t) {
        return std::pair{reinterpret_cast<uintptr_t>(t.resolved.native.Get()), t.dstOff - t.srcOff};
    };
    std::sort(targets.begin(), targets.end(), [&](const auto& a, const auto& b) {
        return std::pair{relation(a), a.srcOff} < std::pair{relation(b), b.srcOff};
    });
    // Different title aliases can name the same destination bytes. Combine
    // overlapping or adjacent copies only for a common source/destination offset.
    size_t mergedCount = 0u;
    for (auto& target : targets) {
        if (mergedCount > 0u) {
            auto& back = targets[mergedCount - 1u];
            if (relation(back) == relation(target) && target.srcOff <= back.srcOff + back.ovBytes) {
                back.ovBytes = (std::max)(back.ovBytes, target.srcOff - back.srcOff + target.ovBytes);
                continue;
            }
        }
        if (&targets[mergedCount] != &target) {
            targets[mergedCount] = std::move(target);
        }
        ++mergedCount;
    }
    targets.resize(mergedCount);
}

// ERROR_RETRY discards an observation made across registry or XMem changes.
HRESULT CollectBufferAliasTargets(
    const pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 titleStart, AliasWriteWindow window, const ID3D12Resource* excludeNative,
    UINT64 expectedRegistryEpoch, UINT64 expectedXmemMapGen, BufferAliasScratch& aliasScratch,
    std::vector<BufferAliasTarget>& targets) noexcept
{
    const auto snapshotMatches = [&]() noexcept {
        return (expectedRegistryEpoch & 1ull) == 0ull &&
               registry.BufferMutationEpoch() == expectedRegistryEpoch &&
               TryGetStableAliasMappingGeneration() == expectedXmemMapGen;
    };
    if (!snapshotMatches()) return HRESULT_FROM_WIN32(ERROR_RETRY);
    {
        const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
        const HRESULT captureHr = aliasScratch.Capture(
            titleStart, window.end - window.begin, expectedXmemMapGen);
        if (FAILED(captureHr)) return captureHr;
    }

    const HRESULT resolveHr = ResolveBufferAliasTargets(registry, nullptr, titleStart, window,
        excludeNative, aliasScratch.ObservedSpans(), targets);
    if (SUCCEEDED(resolveHr) && !snapshotMatches()) {
        targets.clear();
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    return resolveHr;
}

std::optional<bool> HasOverlappingBufferAliasPeek(
    const pc_compat::ScarlettResourceAddressRegistry& registry,
    UINT64 titleBase,
    UINT64 width,
    const ID3D12Resource* selfNative,
    UINT64 curXmemMapGen,
    BufferAliasScratch& aliasScratch) noexcept
{
    if (titleBase < 0x10000ull || width == 0ull || width > UINT64_MAX - titleBase || !selfNative) {
        return false;
    }
    const UINT64 registryEpoch = registry.BufferMutationEpoch();
    if (registry.HasOverlappingBufferAlias(titleBase, width, selfNative)) {
        return true;
    }
    if (TryGetStableAliasMappingGeneration() != curXmemMapGen ||
        FAILED(aliasScratch.Capture(titleBase, width, curXmemMapGen))) {
        return std::nullopt;
    }
    const auto spans = aliasScratch.ObservedSpans();
    const bool found = std::any_of(spans.begin(), spans.end(), [&](const auto& span) {
        return registry.HasOverlappingBufferAlias(span.aliasVa, span.bytes, selfNative);
    });
    if (registry.BufferMutationEpoch() != registryEpoch ||
        TryGetStableAliasMappingGeneration() != curXmemMapGen) {
        return std::nullopt;
    }
    return found;
}

// Per-list POD seen filter (zero COM refs, 512x2 = 1024 entries) for PrepareSelectiveComputeUavReadbacks.
// Already-queued and permanently-rejected entries ignore bufMutEpoch/xmemMapGen; alias-dependent
// and accessibility/capture failures re-check their respective epochs while preventing per-dispatch
// retry loops on the same command list.
struct SelectiveUavListSeenCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        const ID3D12Resource* native = nullptr;
        UINT64 recordingGen = 0ull;
        UINT64 prefixCount = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 sideDestroyEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        bool checkBufMutEpoch = false;
        bool checkXmemMapGen = false;
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, const ID3D12Resource* native) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(list) * 11400714819323198485ull) ^
            (reinterpret_cast<uintptr_t>(native) * 14029467366897019727ull);
        return static_cast<size_t>(h >> 55u) & (kSets - 1u);
    }

    bool Contains(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 curXmemMapGen) const noexcept
    {
        const auto& ways = sets[SetIndex(list, native)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.list == list && e.native == native &&
                e.recordingGen == recordingGen && e.prefixCount == prefixCount &&
                e.sideDestroyEpoch == sideDestroyEpoch &&
                (!e.checkBufMutEpoch || e.bufMutEpoch == bufMutEpoch) &&
                (!e.checkXmemMapGen || e.xmemMapGen == curXmemMapGen)) {
                return true;
            }
        }
        return false;
    }

    void Insert(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 curXmemMapGen,
        bool checkBufMutEpoch = false, bool checkXmemMapGen = false) noexcept
    {
        const size_t setIdx = SetIndex(list, native);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].native == native &&
                ways[w].recordingGen == recordingGen && ways[w].prefixCount == prefixCount &&
                ways[w].sideDestroyEpoch == sideDestroyEpoch) {
                ways[w].bufMutEpoch = bufMutEpoch;
                ways[w].xmemMapGen = curXmemMapGen;
                ways[w].checkBufMutEpoch = checkBufMutEpoch;
                ways[w].checkXmemMapGen = checkXmemMapGen;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{
            list, native, recordingGen, prefixCount, bufMutEpoch, sideDestroyEpoch,
            curXmemMapGen, checkBufMutEpoch, checkXmemMapGen};
    }
};

// Per-list pre-registry skip filter (zero COM refs) for PropagateSelectiveComputeUavCrossAliases.
// Eliminates TryPeekByNativeMetadata shared locks for textures and non-aliased buffers.
struct CrossAliasListSkipCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    struct Entry {
        const ScarlettCommandList* list = nullptr;
        const ID3D12Resource* native = nullptr;
        UINT64 recordingGen = 0ull;
        UINT64 prefixCount = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 sideDestroyEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        bool checkEpochs = false;
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ScarlettCommandList* list, const ID3D12Resource* native) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(list) * 11400714819323198485ull) ^
            (reinterpret_cast<uintptr_t>(native) * 14029467366897019727ull);
        return static_cast<size_t>(h >> 55u) & (kSets - 1u);
    }

    bool Contains(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 xmemMapGen) const noexcept
    {
        const auto& ways = sets[SetIndex(list, native)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.list == list && e.native == native &&
                e.recordingGen == recordingGen && e.prefixCount == prefixCount &&
                e.sideDestroyEpoch == sideDestroyEpoch &&
                (!e.checkEpochs || (e.bufMutEpoch == bufMutEpoch && e.xmemMapGen == xmemMapGen))) {
                return true;
            }
        }
        return false;
    }

    void Insert(
        const ScarlettCommandList* list, const ID3D12Resource* native,
        UINT64 recordingGen, UINT64 prefixCount,
        UINT64 bufMutEpoch, UINT64 sideDestroyEpoch, UINT64 xmemMapGen,
        bool checkEpochs) noexcept
    {
        const size_t setIdx = SetIndex(list, native);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].list == list && ways[w].native == native &&
                ways[w].recordingGen == recordingGen && ways[w].prefixCount == prefixCount &&
                ways[w].sideDestroyEpoch == sideDestroyEpoch) {
                ways[w].bufMutEpoch = bufMutEpoch;
                ways[w].xmemMapGen = xmemMapGen;
                ways[w].checkEpochs = checkEpochs;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = Entry{
            list, native, recordingGen, prefixCount, bufMutEpoch, sideDestroyEpoch, xmemMapGen, checkEpochs};
    }
};

// Cross-list positive + negative alias cache (zero COM refs) for PropagateSelectiveComputeUavCrossAliases.
struct BufferAliasMetaCache {
    static constexpr size_t kSets = 512u;
    static constexpr size_t kWays = 2u;
    static constexpr uint8_t kNoAlias = 1u;
    static constexpr uint8_t kHasAlias = 2u;

    struct Entry {
        const ID3D12Resource* srcNative = nullptr;
        UINT64 srcToken = 0ull;
        UINT64 bufMutEpoch = 0ull;
        UINT64 xmemMapGen = 0ull;
        ID3D12Resource* dstNativeRaw = nullptr;
        UINT64 dstToken = 0ull;
        UINT64 dstBaseAddr = 0ull;
        UINT64 dstBackingBytes = 0ull;
        UINT64 srcOff = 0ull;
        UINT64 dstOff = 0ull;
        UINT64 ovBytes = 0ull;
        uint8_t status = 0u;
        // An empty key covers the whole registration. A bounded key can
        // represent only a negative result for that window.
        AliasWriteWindow window{};
    };
    std::array<std::array<Entry, kWays>, kSets> sets{};
    std::array<uint8_t, kSets> nextWay{};

    static size_t SetIndex(const ID3D12Resource* native, UINT64 token, AliasWriteWindow window) noexcept
    {
        const uint64_t h =
            (reinterpret_cast<uintptr_t>(native) * 11400714819323198485ull) ^
            (token * 14029467366897019727ull);
        const uint64_t windowHash = window.Empty() ? 0ull :
            (window.begin * 9650029242287828579ull) ^ (window.end * 2870177450012600261ull);
        return static_cast<size_t>((h ^ windowHash) >> 55u) & (kSets - 1u);
    }

    const Entry* Lookup(
        const ID3D12Resource* srcNative, UINT64 srcToken,
        UINT64 bufMutEpoch, UINT64 xmemMapGen, AliasWriteWindow window = {}) const noexcept
    {
        const auto& ways = sets[SetIndex(srcNative, srcToken, window)];
        for (size_t w = 0u; w < kWays; ++w) {
            const Entry& e = ways[w];
            if (e.status != 0u &&
                e.srcNative == srcNative &&
                e.srcToken == srcToken &&
                e.bufMutEpoch == bufMutEpoch &&
                e.xmemMapGen == xmemMapGen &&
                e.window.begin == window.begin && e.window.end == window.end) {
                return &e;
            }
        }
        return nullptr;
    }

    void Insert(const Entry& entry) noexcept
    {
        const size_t setIdx = SetIndex(entry.srcNative, entry.srcToken, entry.window);
        auto& ways = sets[setIdx];
        for (size_t w = 0u; w < kWays; ++w) {
            if (ways[w].srcNative == entry.srcNative && ways[w].srcToken == entry.srcToken &&
                ways[w].window.begin == entry.window.begin && ways[w].window.end == entry.window.end) {
                ways[w] = entry;
                return;
            }
        }
        const size_t victim = static_cast<size_t>(nextWay[setIdx]++ & 1u);
        ways[victim] = entry;
    }
};

struct SelectiveUavTlsCaches {
    BufferAliasScratch aliasScratch{};
    SelectiveUavListSeenCache listSeenCache{};
    CrossAliasListSkipCache crossAliasSkipCache{};
    BufferAliasMetaCache bufferAliasMetaCache{};
    std::vector<pc_compat::GpuWrittenResourceTracker::ByteRange> writableRanges;
    std::vector<ScarlettResourceAddressRegistry::SpanMetadata> readbackBindings;
};

SelectiveUavTlsCaches* GetSelectiveUavTlsCaches() noexcept
{
    thread_local std::unique_ptr<SelectiveUavTlsCaches> s_tls;
    if (!s_tls) {
        s_tls.reset(new (std::nothrow) SelectiveUavTlsCaches());
    }
    return s_tls.get();
}

constexpr UINT64 kMaxCoherentReadbackBytes = 1024ull * 1024ull;
// Keep large WC and GPU-only cull/indirect scratch off PCIe readback copies.
constexpr UINT64 kMaxSmallWcReadbackBytes = 64ull * 1024ull;
constexpr UINT64 kMaxAliasedReadbackBytes = 1024ull * 1024ull;
constexpr size_t kMaxSelectiveEntriesPerList = 32u;
constexpr UINT64 kMaxSelectiveBytesPerList = 4ull * 1024ull * 1024ull;

struct SelectiveReadbackBudget {
    size_t count = 0u;
    UINT64 bytes = 0ull;

    explicit SelectiveReadbackBudget(const CommandListCoreSideState* side) noexcept
    {
        if (!side) return;
        for (const auto& rb : side->placedBufferReadbacks) {
            if (rb.deferAfterCopyToSubmit) {
                ++count;
                bytes += rb.rowBytes;
            }
        }
    }

    bool Fits(UINT64 additionalBytes) const noexcept
    {
        return count < kMaxSelectiveEntriesPerList && bytes < kMaxSelectiveBytesPerList &&
            additionalBytes <= kMaxSelectiveBytesPerList - bytes;
    }
};

bool NeedsUnboundedUavReadback(
    std::span<const ComputeBufferAliasWriter> writers, ID3D12Resource* resource) noexcept
{
    bool hasBoundedWriter = false;
    for (const auto& writer : writers) {
        if (writer.resource != resource) continue;
        if (writer.end == UINT64_MAX) return true;
        hasBoundedWriter = true;
    }
    return !hasBoundedWriter;
}

void RecordSelectiveUavReadback(
    ScarlettCommandList& list, CommandListCoreSideState& side,
    pc_compat::PlacedBufferReadback&& rb)
{
    side.placedBufferReadbacks.push_back(std::move(rb));
    const auto& record = side.placedBufferReadbacks.back();
    // The epilogue snapshot is unconditional. A suppressed dispatch must
    // still have a valid pre-dispatch baseline to compare against.
    if (side.predicationBuffer) {
        list.desktop->SetPredication(nullptr, 0ull, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    CommonCopyBarrierContext barriers{};
    barriers.AddTransition(
        record.source.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
        D3D12_RESOURCE_STATE_COPY_SOURCE, &side,
        list.computeRecording.UmaPoolStateBeforeCopy(record.source.Get()));
    CommonCopyBarrierContext::PreSync(list.desktop.Get(), record.source.Get(), true, &barriers);
    list.desktop->CopyBufferRegion(
        record.readback.Get(), record.compareBeforeOffset, record.source.Get(),
        record.SelectiveNativeOffset(), record.rowBytes);
    barriers.Restore(list.desktop.Get());
    if (side.predicationBuffer) {
        list.desktop->SetPredication(side.predicationBuffer, side.predicationOffset, side.predicationOp);
    }
    pc_compat::NotePlacedBufferReadbackQueued();
    g_selectiveUavProf.queued.fetch_add(1ull, std::memory_order_relaxed);
}

} // namespace

static void PrepareUnboundedComputeUavReadbacks(
    ScarlettCommandList* list,
    std::span<const ComputeBufferAliasWriter> writers,
    std::span<ID3D12Resource* const> uavResources) noexcept
try
{
    if (!list || list->closed || !list->desktop || !list->resourceRegistry ||
        uavResources.empty()) {
        return;
    }

    const bool profEnabled = IsPhaseProfileEnabledFast();
    CommandListCoreSideState* side = FindSideState(list);
    SelectiveReadbackBudget budget(side);
    if (!budget.Fits(0ull)) return;

    SelectiveUavTlsCaches* const tls = GetSelectiveUavTlsCaches();
    if (!tls) {
        return;
    }

    const UINT64 recGen = list->recordingGeneration;
    const UINT64 prefixCount = static_cast<UINT64>(list->recordingPrefixes.size());
    const UINT64 bufMutEpoch = list->resourceRegistry->BufferMutationEpoch();
    const UINT64 sideDestroyEpoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);
    UINT64 curXmemMapGen = pc_compat::mapped_identity::MappingGeneration();

    auto& tlSeenCache = tls->listSeenCache;
    auto& tlWritableRanges = tls->writableRanges;
    auto& sharedCache = SharedSelectiveUavReadbackCache::Instance();
    using SharedCache = SharedSelectiveUavReadbackCache;

    ID3D12Device* device = list->cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;

    for (ID3D12Resource* rawNative : uavResources) {
        if (!rawNative || !NeedsUnboundedUavReadback(writers, rawNative)) {
            continue;
        }
        if (!budget.Fits(0ull)) {
            break;
        }
        if (tlSeenCache.Contains(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen)) {
            continue;
        }
        if (side) {
            bool alreadyTracked = false;
            for (const auto& existing : side->placedBufferReadbacks) {
                if (existing.source.Get() == rawNative && !existing.selectiveRegistrationToken &&
                    (existing.deferAfterCopyToSubmit || existing.compareBeforeOffset != UINT64_MAX)) {
                    alreadyTracked = true;
                    break;
                }
            }
            if (alreadyTracked) {
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                continue;
            }
        }

        const UINT64 metaStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        auto finishMetaTimer = [&]() noexcept {
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > metaStartQpc) {
                    g_selectiveUavProf.metaTicks.fetch_add(now - metaStartQpc, std::memory_order_relaxed);
                }
            }
        };

        // The native-only readback uses one title range starting at native byte
        // zero. Projected writes require the actual binding that produced them.
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata spanMeta{};
        if (!list->resourceRegistry->TryPeekByNativeMetadata(rawNative, spanMeta) ||
            !spanMeta.hasProxy || spanMeta.isProjectedBuffer || spanMeta.hasOtherNativeBindings ||
            spanMeta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            spanMeta.scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            spanMeta.baseAddress < 0x10000ull ||
            spanMeta.backingBytes == 0ull ||
            spanMeta.backingBytes > kMaxCoherentReadbackBytes ||
            (spanMeta.backingBytes & 3ull) != 0ull) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 peekWidth = spanMeta.scarlettDesc.Width;
        if (peekWidth == 0ull || peekWidth > kMaxCoherentReadbackBytes || (peekWidth & 3ull) != 0ull ||
            peekWidth > spanMeta.backingBytes || peekWidth > spanMeta.desc.Width) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        SharedCache::LookupResult cached = sharedCache.Lookup(
            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
            peekWidth, bufMutEpoch, curXmemMapGen);
        if (cached.status == SharedCache::kRejectPermanent) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        if (cached.status == SharedCache::kRejectNeedsAlias) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
            continue;
        }
        if (cached.status == SharedCache::kRejectUnmappedForMapGen ||
            cached.status == SharedCache::kRejectCaptureFailForMapGen) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
            continue;
        }

        uint8_t metaStatus = cached.status;
        SharedCache::StaticMeta staticMeta = cached.staticMeta;
        bool eligibleOnlyViaAlias = false;
        if (metaStatus == SharedCache::kStatusNone) {
            // Fast lock-free revalidation when immutable per-(native, token) XMem region
            // semantics were already classified on an earlier xmemMapGen: skip GetPrivateData,
            // GetHeapProperties, and XMemCompatQueryRegionMetadata (state.mappingLock!).
            bool classifiedFast = false;
            if (staticMeta.valid &&
                (staticMeta.isSmallWcOrCoherent ||
                 staticMeta.gpuOptimalFromReservation ||
                 staticMeta.isNonStreaming)) {
                if (!staticMeta.isSmallWcOrCoherent) {
                    const std::optional<bool> isAliased = peekWidth < kMaxAliasedReadbackBytes
                        ? HasOverlappingBufferAliasPeek(
                            *list->resourceRegistry, spanMeta.baseAddress, peekWidth, rawNative,
                            curXmemMapGen, tls->aliasScratch)
                        : std::optional<bool>{false};
                    if (!isAliased.has_value()) {
                        finishMetaTimer();
                        continue;
                    }
                    if (!*isAliased) {
                        if (staticMeta.isGpuOptimalNonCoherent) {
                            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, curXmemMapGen, SharedCache::kRejectNeedsAlias, &staticMeta);
                        finishMetaTimer();
                        tlSeenCache.Insert(
                            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                            /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
                        continue;
                    }
                    eligibleOnlyViaAlias = true;
                }
                UINT64 probeCpuVa = 0ull;
                const DWORD umaState = pc_compat::mapped_identity::QueryUmaRange(
                    spanMeta.baseAddress, static_cast<SIZE_T>(peekWidth), &probeCpuVa);
                if (umaState == MEM_RESERVE) {
                    metaStatus = staticMeta.fullRangeGpuWritable
                        ? SharedCache::kEligibleXmemFullWritable
                        : SharedCache::kEligibleGeneral;
                    classifiedFast = true;
                } else if (staticMeta.isPrivateCommitted ||
                           (umaState == MEM_COMMIT && staticMeta.confirmedWithoutRemapCheck)) {
                    metaStatus = staticMeta.confirmedWithoutRemapCheck
                        ? SharedCache::kEligibleXmemConfirmed
                        : (staticMeta.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                    classifiedFast = true;
                    if (!eligibleOnlyViaAlias) {
                        const UINT64 postFastGen = pc_compat::mapped_identity::MappingGeneration();
                        const UINT64 storeGen = (postFastGen == curXmemMapGen) ? postFastGen : 0ull;
                        curXmemMapGen = postFastGen;
                        if (storeGen != 0ull || staticMeta.isPrivateCommitted) {
                            sharedCache.StoreStatus(
                                rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                                bufMutEpoch, storeGen, metaStatus, &staticMeta);
                        }
                    }
                }
            }

            if (!classifiedFast) {
                if (IsNativeResourceInPlaceTagged(rawNative) ||
                    (HasWritableBufferBackingLayouts() && GetWritableBufferBackingLayout(*rawNative))) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, curXmemMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }
                D3D12_HEAP_PROPERTIES heap{};
                if (FAILED(rawNative->GetHeapProperties(&heap, nullptr)) ||
                    (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, curXmemMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }

                const UINT64 preProbeMapGen = pc_compat::mapped_identity::MappingGeneration();
                const auto xmemProbe = ProbeFastXMemRegionForReadback(spanMeta.baseAddress, peekWidth);
                const UINT64 postProbeMapGen = pc_compat::mapped_identity::MappingGeneration();
                curXmemMapGen = postProbeMapGen;
                if (xmemProbe.coversFullRange && !xmemProbe.fullRangeGpuWritable) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postProbeMapGen, SharedCache::kRejectPermanent);
                    finishMetaTimer();
                    tlSeenCache.Insert(
                        list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                        /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
                    continue;
                }
                const bool isSmallWc = peekWidth <= kMaxSmallWcReadbackBytes;
                // GPU-optimal physical pools (XMEM_GRAPHICS) are mapped PAGE_READWRITE on host
                // without PAGE_WRITECOMBINE; unless explicitly marked GPU-coherent/uncached or
                // aliased with another buffer, cap >64 KiB GPU-optimal compute scratch off readback.
                const bool isGpuOptimalNonCoherent =
                    xmemProbe.hasMetadata &&
                    xmemProbe.sem.isGpuOptimalBandwidth &&
                    !xmemProbe.sem.gpuCoherentOrUncached;
                const bool isCoherent =
                    !xmemProbe.sem.cpuWriteCombine &&
                    !isGpuOptimalNonCoherent &&
                    (peekWidth <= kMaxCoherentReadbackBytes);
                if (xmemProbe.hasMetadata) {
                    const bool validCategory =
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::PrivateCommitted ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::StaticGraphicsSection ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::DynamicPhysicalPool ||
                        xmemProbe.mappingCategory == pc_compat::ScarlettPhysicalMappingCategory::AliasedPhysicalSection;
                    staticMeta.valid = true;
                    staticMeta.isPrivateCommitted = xmemProbe.isPrivateCommitted;
                    staticMeta.isNonStreaming = xmemProbe.isNonStreamingCategory;
                    staticMeta.isSmallWcOrCoherent = isSmallWc || isCoherent;
                    staticMeta.isGpuOptimalNonCoherent = isGpuOptimalNonCoherent;
                    staticMeta.gpuOptimalFromReservation = xmemProbe.gpuOptimalFromReservation;
                    staticMeta.fullRangeGpuWritable = xmemProbe.fullRangeGpuWritable;
                    staticMeta.confirmedWithoutRemapCheck =
                        xmemProbe.coversFullRange &&
                        validCategory &&
                        xmemProbe.fullRangeGpuWritable &&
                        xmemProbe.protAllowsWrite &&
                        (!xmemProbe.isDemandCommit || xmemProbe.singlePage4k);
                }
                if (isSmallWc || isCoherent) {
                    const UINT64 storeMapGen =
                        (postProbeMapGen == preProbeMapGen) ? postProbeMapGen : 0ull;
                    metaStatus = xmemProbe.confirmedCommittedWritable
                        ? SharedCache::kEligibleXmemConfirmed
                        : (xmemProbe.hasMetadata && xmemProbe.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                    if (storeMapGen != 0ull || staticMeta.valid || metaStatus == SharedCache::kEligibleGeneral) {
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, storeMapGen,
                            (storeMapGen != 0ull || staticMeta.isPrivateCommitted ||
                             metaStatus == SharedCache::kEligibleGeneral)
                                ? metaStatus
                                : SharedCache::kStatusNone,
                            staticMeta.valid ? &staticMeta : nullptr);
                    }
                } else {
                    const std::optional<bool> isAliased = peekWidth < kMaxAliasedReadbackBytes
                        ? HasOverlappingBufferAliasPeek(
                            *list->resourceRegistry, spanMeta.baseAddress, peekWidth, rawNative,
                            curXmemMapGen, tls->aliasScratch)
                        : std::optional<bool>{false};
                    if (!isAliased.has_value()) {
                        finishMetaTimer();
                        continue;
                    }
                    if (!*isAliased) {
                        if (isGpuOptimalNonCoherent) {
                            g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                        }
                        sharedCache.StoreStatus(
                            rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                            bufMutEpoch, curXmemMapGen, SharedCache::kRejectNeedsAlias,
                            staticMeta.valid ? &staticMeta : nullptr);
                        finishMetaTimer();
                        tlSeenCache.Insert(
                            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                            /*checkBufMutEpoch=*/true, /*checkXmemMapGen=*/true);
                        continue;
                    }
                    eligibleOnlyViaAlias = true;
                    metaStatus = xmemProbe.confirmedCommittedWritable
                        ? SharedCache::kEligibleXmemConfirmed
                        : (xmemProbe.hasMetadata && xmemProbe.fullRangeGpuWritable
                               ? SharedCache::kEligibleXmemFullWritable
                               : SharedCache::kEligibleGeneral);
                }
            }
        }

        // Only acquire COM refs from ScarlettResourceAddressRegistry after passing all
        // metadata/heap/GPU-optimal/alias eligibility filters.
        pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
        if (!list->resourceRegistry->ResolveByNative(rawNative, resolved) ||
            !resolved.native || !resolved.proxy || resolved.isProjectedBuffer || resolved.token != spanMeta.token ||
            resolved.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        auto* const proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
        if (!proxy || !proxy->ActiveCpuAddress() ||
            proxy->ScarlettDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            proxy->TitleAddress() != resolved.baseAddress) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 width = proxy->ScarlettDesc().Width;
        if (width == 0ull || width > kMaxCoherentReadbackBytes || (width & 3ull) != 0ull ||
            width > proxy->ActiveCpuBytes() || width > resolved.backingBytes ||
            width > resolved.desc.Width) {
            finishMetaTimer();
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        finishMetaTimer();

        const bool xmemConfirmedWritable = (metaStatus == SharedCache::kEligibleXmemConfirmed);
        const bool xmemFullRangeWritable =
            xmemConfirmedWritable || (metaStatus == SharedCache::kEligibleXmemFullWritable);
        const bool allowTemplateCache =
            (curXmemMapGen != 0ull || staticMeta.isPrivateCommitted) &&
            xmemFullRangeWritable && !eligibleOnlyViaAlias;

        void* const cpuBacking = proxy->ActiveCpuAddress();
        UINT64 sliceBegin = 0ull;
        UINT64 sliceEnd = width & ~3ull;
        pc_compat::PlacedBufferReadback rb{};
        const bool reusedCapture = allowTemplateCache &&
            cached.hasTemplate &&
            cached.templateBacking == cpuBacking &&
            cached.templateWidth == width &&
            cached.sliceEnd > cached.sliceBegin;
        if (reusedCapture) {
            sliceBegin = cached.sliceBegin;
            sliceEnd = cached.sliceEnd;
            rb = std::move(cached.templateRb);
            g_selectiveUavProf.tplHit.fetch_add(1ull, std::memory_order_relaxed);
        } else if (xmemConfirmedWritable) {
            g_selectiveUavProf.fastConfirm.fetch_add(1ull, std::memory_order_relaxed);
        } else if (!xmemFullRangeWritable) {
            const UINT64 accStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            pc_compat::GpuWrittenResourceTracker::Instance().RegisterNativeTitleSpan(
                resolved.native.Get(), resolved.baseAddress, width);
            const bool hasWritable =
                pc_compat::GpuWrittenResourceTracker::Instance().QueryClippedGpuWritableSubranges(
                    resolved.native.Get(), 0ull, width, tlWritableRanges) &&
                !tlWritableRanges.empty();
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > accStartQpc) {
                    g_selectiveUavProf.accessTicks.fetch_add(now - accStartQpc, std::memory_order_relaxed);
                }
            }
            if (!hasWritable) {
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
            sliceBegin = tlWritableRanges.front().begin & ~3ull;
            sliceEnd = (std::min)(width, tlWritableRanges.back().end) & ~3ull;
        }
        if (sliceEnd <= sliceBegin) {
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }
        const UINT64 sliceBytes = sliceEnd - sliceBegin;
        if (sliceBytes > kMaxCoherentReadbackBytes || !budget.Fits(sliceBytes)) {
            g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        if (!reusedCapture && !xmemConfirmedWritable) {
            const UINT64 accStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            const auto backing = reinterpret_cast<UINT_PTR>(cpuBacking);
            const bool accessible =
                IsScarlettUmaRangeAccessible(backing, sliceBegin, sliceBytes, /*needWrite=*/true);
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > accStartQpc) {
                    g_selectiveUavProf.accessTicks.fetch_add(now - accStartQpc, std::memory_order_relaxed);
                }
            }
            if (!accessible) {
                g_selectiveUavProf.accFail.fetch_add(1ull, std::memory_order_relaxed);
                const UINT64 postAccGen = pc_compat::mapped_identity::MappingGeneration();
                curXmemMapGen = postAccGen;
                if (postAccGen != 0ull &&
                    IsXMemRangeUnmappedPlaceholder(resolved.baseAddress + sliceBegin, sliceBytes) &&
                    pc_compat::mapped_identity::MappingGeneration() == postAccGen) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postAccGen, SharedCache::kRejectUnmappedForMapGen,
                        staticMeta.valid ? &staticMeta : nullptr);
                }
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
        }

        // Capture mapping generation BEFORE acquiring a readback staging slice so failed
        // captures never waste staging slab cursor space or acquire SmallReadbackStagingPool::mutex_.
        rb.titleBacking = cpuBacking;
        rb.destinationOffset = sliceBegin;
        rb.rowBytes = rb.titlePitch = static_cast<UINT>(sliceBytes);
        rb.hostFootprint = {
            0ull,
            {DXGI_FORMAT_UNKNOWN, static_cast<UINT>(sliceBytes), 1u, 1u, static_cast<UINT>(sliceBytes)}
        };
        if (!reusedCapture) {
            const UINT64 preCapGen = pc_compat::mapped_identity::MappingGeneration();
            const UINT64 capStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
            const bool captured = rb.CaptureMappingGeneration();
            if (profEnabled) {
                const UINT64 now = QueryUavProfQpc();
                if (now > capStartQpc) {
                    g_selectiveUavProf.captureTicks.fetch_add(now - capStartQpc, std::memory_order_relaxed);
                }
            }
            const UINT64 postCapGen = pc_compat::mapped_identity::MappingGeneration();
            curXmemMapGen = postCapGen;
            if (!captured) {
                g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                if (postCapGen != 0ull && postCapGen == preCapGen) {
                    sharedCache.StoreStatus(
                        rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                        bufMutEpoch, postCapGen, SharedCache::kRejectCaptureFailForMapGen,
                        staticMeta.valid ? &staticMeta : nullptr);
                }
                tlSeenCache.Insert(
                    list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                    /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/true);
                continue;
            }
            if (allowTemplateCache &&
                (staticMeta.isPrivateCommitted ||
                 (postCapGen != 0ull && postCapGen == preCapGen))) {
                sharedCache.StoreTemplate(
                    rawNative, spanMeta.token, spanMeta.baseAddress, spanMeta.backingBytes,
                    bufMutEpoch, metaStatus, staticMeta, cpuBacking, width, sliceBegin, sliceEnd,
                    postCapGen, rb);
            }
        }

        if (!side) {
            side = GetOrCreateSideState(list);
            if (!side) {
                return;
            }
        }
        if (!device && SUCCEEDED(list->desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) {
            device = holdDevice.Get();
        }
        if (!device) {
            return;
        }
        ComPtr<ID3D12Resource> staging;
        UINT64 slabOffset = 0ull;
        const UINT64 stgStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        const bool acquiredStaging =
            SmallReadbackStagingPool::Instance().AcquireSlice(
                device, 2ull * sliceBytes, staging, slabOffset) &&
            staging != nullptr;
        if (profEnabled) {
            const UINT64 now = QueryUavProfQpc();
            if (now > stgStartQpc) {
                g_selectiveUavProf.stageTicks.fetch_add(now - stgStartQpc, std::memory_order_relaxed);
            }
        }
        if (!acquiredStaging) {
            tlSeenCache.Insert(
                list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
                /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
            continue;
        }

        const UINT64 recStartQpc = profEnabled ? QueryUavProfQpc() : 0ull;
        rb.source = resolved.native;
        rb.destination = resolved.native;
        rb.titleBuffer = resolved.proxy;
        rb.readback = std::move(staging);
        rb.hostFootprint.Offset = slabOffset + sliceBytes;
        rb.compareBeforeOffset = slabOffset;
        rb.destinationWriteEpoch =
            pc_compat::GpuWrittenResourceTracker::Instance().QueryWriteEpoch(resolved.native.Get());
        rb.deferAfterCopyToSubmit = true;
        rb.notifyUmaDirtyOnPublish = true;

        RecordSelectiveUavReadback(*list, *side, std::move(rb));
        if (profEnabled) {
            const UINT64 now = QueryUavProfQpc();
            if (now > recStartQpc) {
                g_selectiveUavProf.recordTicks.fetch_add(now - recStartQpc, std::memory_order_relaxed);
            }
        }
        tlSeenCache.Insert(
            list, rawNative, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen,
            /*checkBufMutEpoch=*/false, /*checkXmemMapGen=*/false);
        ++budget.count;
        budget.bytes += sliceBytes;
    }
}
catch (...) {}

namespace {

void PrepareBoundedComputeUavReadbacks(
    ScarlettCommandList& list, std::span<const ComputeBufferAliasWriter> writers)
{
    if (writers.empty()) return;
    auto& profile = g_selectiveUavProf;
    ScopedPhaseTimer boundedTimer(profile.boundedTicks, &profile.boundedCalls);
    auto* tls = GetSelectiveUavTlsCaches();
    if (!tls) return;
    auto* side = FindSideState(&list);
    SelectiveReadbackBudget budget(side);
    const auto mappingGen = TryGetStableAliasMappingGeneration();
    if (!mappingGen || !budget.Fits(0ull)) return;

    auto& registry = *list.resourceRegistry;
    auto& bindings = tls->readbackBindings;
    ID3D12Device* device = list.cachedDesktopDevice.Get();
    ComPtr<ID3D12Device> holdDevice;
    const auto recordBinding = [&](const ComputeBufferAliasWriter& writer,
                                   const ScarlettResourceAddressRegistry::SpanMetadata& meta) {
        if (!meta.hasProxy || !meta.token || meta.baseAddress < 0x10000ull ||
            meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            meta.scarlettDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
            meta.nativeBaseOffset >= meta.desc.Width) return;
        const UINT64 logicalBytes = (std::min)({meta.scarlettDesc.Width, meta.backingBytes,
                                              meta.desc.Width - meta.nativeBaseOffset});
        const UINT64 windowBegin = (std::max)(writer.begin, meta.nativeBaseOffset);
        const UINT64 windowEnd = (std::min)(writer.end, meta.nativeBaseOffset + logicalBytes);
        if (windowBegin >= windowEnd ||
            windowEnd - meta.nativeBaseOffset > UINTPTR_MAX - meta.baseAddress) return;

        for (UINT64 begin = windowBegin; begin < windowEnd && budget.Fits(0ull);) {
            ScopedPhaseTimer coverageTimer(profile.boundedCoverageTicks, &profile.boundedCoverageCalls);
            UINT64 next = windowEnd;
            UINT64 alreadyCoveredEnd = begin;
            if (side) {
                // Preserve the earliest GPU baseline for each byte. A subsequent
                // partially overlapping UAV must capture only its uncovered tail.
                for (const auto& rb : side->placedBufferReadbacks) {
                    if (!rb.MatchesSelectiveRecording(writer.resource, meta.token, *mappingGen)) continue;
                    const UINT64 recordedBegin = rb.SelectiveNativeOffset();
                    const UINT64 recordedEnd = recordedBegin + rb.rowBytes;
                    if (recordedBegin <= begin) {
                        alreadyCoveredEnd = (std::max)(alreadyCoveredEnd, recordedEnd);
                    } else {
                        next = (std::min)(next, recordedBegin);
                    }
                }
            }
            coverageTimer.Stop();
            if (alreadyCoveredEnd > begin) {
                begin = alreadyCoveredEnd;
                continue;
            }
            const UINT64 sourceOffset = begin;
            const UINT64 titleOffset = begin - meta.nativeBaseOffset;
            const UINT64 bytes = next - begin;
            begin = next;
            if (bytes > kMaxCoherentReadbackBytes || !budget.Fits(bytes)) {
                g_selectiveUavProf.budgetSkip.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }

            const UINT64 titleStart = meta.baseAddress + titleOffset;
            ScopedPhaseTimer probeTimer(profile.boundedProbeTicks, &profile.boundedProbeCalls);
            const auto probe = ProbeFastXMemRegionForReadback(titleStart, bytes);
            probeTimer.Stop();
            if (probe.coversFullRange && !probe.fullRangeGpuWritable) continue;
            const bool gpuOptimal = probe.hasMetadata && probe.sem.isGpuOptimalBandwidth &&
                !probe.sem.gpuCoherentOrUncached;
            if (bytes > kMaxSmallWcReadbackBytes && (gpuOptimal || probe.sem.cpuWriteCombine)) {
                ScopedPhaseTimer aliasTimer(profile.boundedAliasTicks, &profile.boundedAliasCalls);
                const auto aliased = HasOverlappingBufferAliasPeek(
                    registry, titleStart, bytes, writer.resource, *mappingGen, tls->aliasScratch);
                if (!aliased.value_or(false)) {
                    if (gpuOptimal) g_selectiveUavProf.gpuOptSkip.fetch_add(1ull, std::memory_order_relaxed);
                    continue;
                }
            }

            ScopedPhaseTimer validateTimer(profile.boundedValidateTicks, &profile.boundedValidateCalls);
            ScarlettResourceAddressRegistry::ResolvedEntry resolved{};
            if (!registry.ResolveBufferRegistration(meta.token, resolved) ||
                resolved.native.Get() != writer.resource || resolved.baseAddress != meta.baseAddress ||
                resolved.nativeBaseOffset != meta.nativeBaseOffset ||
                resolved.scarlettDesc.Width < titleOffset + bytes ||
                resolved.backingBytes < titleOffset + bytes) continue;
            auto* proxy = pc_compat::ScarlettResource::TryFromResource(resolved.proxy.Get());
            if (!proxy || proxy->TitleAddress() != resolved.baseAddress ||
                !proxy->ActiveCpuAddress() || proxy->ActiveCpuBytes() < titleOffset + bytes) continue;

            mapped_identity::PhysicalLayoutLease physicalLayout;
            if (HasWritableBufferBackingLayouts()) {
                bool hasBackingLayout = false;
                physicalLayout = GetWritableBufferRegistrationLayout(resolved, &hasBackingLayout);
                // A late join carries its own window lease on the same backing.
                if (hasBackingLayout && (!physicalLayout ||
                    reinterpret_cast<UINT64>(proxy->ActiveCpuAddress()) != resolved.baseAddress)) continue;
            }

            D3D12_HEAP_PROPERTIES heap{};
            if (IsNativeResourceInPlaceTagged(writer.resource) ||
                FAILED(GetBufferBackingHeapProperties(*writer.resource, &heap, nullptr)) ||
                (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_CUSTOM)) continue;

            pc_compat::PlacedBufferReadback rb{};
            rb.source = resolved.native;
            rb.destination = std::move(resolved.native);
            rb.titleBuffer = std::move(resolved.proxy);
            rb.titleBacking = proxy->ActiveCpuAddress();
            rb.destinationOffset = titleOffset;
            rb.rowBytes = rb.titlePitch = static_cast<UINT>(bytes);
            rb.hostFootprint = {0ull, {DXGI_FORMAT_UNKNOWN, rb.rowBytes, 1u, 1u, rb.rowBytes}};
            rb.deferAfterCopyToSubmit = true;
            rb.notifyUmaDirtyOnPublish = true;
            rb.selectiveRegistrationToken = meta.token;
            rb.selectiveNativeOffset = sourceOffset;
            if (!probe.confirmedCommittedWritable &&
                !IsScarlettUmaRangeAccessible(reinterpret_cast<UINT_PTR>(rb.titleBacking), titleOffset, bytes, true)) {
                g_selectiveUavProf.accFail.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            if (!rb.CaptureMappingGeneration() || !rb.MatchesSelectiveRecording(writer.resource, meta.token, *mappingGen) ||
                TryGetStableAliasMappingGeneration() != mappingGen ||
                (physicalLayout && !rb.CaptureSelectivePhysicalLayout(std::move(physicalLayout)))) {
                g_selectiveUavProf.capFail.fetch_add(1ull, std::memory_order_relaxed);
                continue;
            }
            validateTimer.Stop();
            ScopedPhaseTimer stageRecordTimer(profile.boundedStageRecordTicks, &profile.boundedStageRecordCalls);
            if (!side) {
                side = GetOrCreateSideState(&list);
                if (!side) return;
            }
            if (!device && SUCCEEDED(list.desktop->GetDevice(IID_PPV_ARGS(holdDevice.GetAddressOf())))) {
                device = holdDevice.Get();
            }
            UINT64 stagingOffset = 0ull;
            if (!device || !SmallReadbackStagingPool::Instance().AcquireSlice(
                    device, 2ull * bytes, rb.readback, stagingOffset) || !rb.readback) continue;
            rb.hostFootprint.Offset = stagingOffset + bytes;
            rb.compareBeforeOffset = stagingOffset;
            RecordSelectiveUavReadback(list, *side, std::move(rb));
            ++budget.count;
            budget.bytes += bytes;
        }
    };

    for (const auto& writer : writers) {
        if (!budget.Fits(0ull)) break;
        if (!writer.resource || writer.end == UINT64_MAX || writer.begin >= writer.end) continue;
        ScopedPhaseTimer metadataTimer(profile.boundedMetadataTicks, &profile.boundedMetadataCalls);
        ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (!registry.TryPeekByNativeMetadata(writer.resource, meta)) continue;
        if (!meta.hasOtherNativeBindings) {
            metadataTimer.Stop();
            recordBinding(writer, meta);
        } else if (SUCCEEDED(registry.CollectBufferMetadataByNative(writer.resource, bindings))) {
            metadataTimer.Stop();
            for (const auto& binding : bindings) recordBinding(writer, binding);
        }
    }
}

} // namespace

void PrepareSelectiveComputeUavReadbacks(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::span<ID3D12Resource* const> uavResources) noexcept
try
{
    if (!list || list->closed || !list->desktop || !list->resourceRegistry ||
        GetCachedListType(list) == D3D12_COMMAND_LIST_TYPE_BUNDLE) return;
    ScopedPhaseTimer prepTimer(g_selectiveUavProf.prepTicks);
    PrepareBoundedComputeUavReadbacks(*list, writers);
    PrepareUnboundedComputeUavReadbacks(list, writers, uavResources);
}
catch (...) {}

namespace {

UINT64 BufferAliasSourceWidth(const pc_compat::ScarlettResourceAddressRegistry::SpanMetadata& meta) noexcept
{
    if (meta.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || meta.baseAddress < 0x10000ull ||
        (meta.desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u) {
        return 0ull;
    }
    return BufferAliasBackingWidth(meta.backingBytes, meta.nativeBaseOffset, meta.desc.Width);
}

HRESULT GetBufferAliasTitleStart(const ScarlettResourceAddressRegistry::SpanMetadata& binding,
                                 AliasWriteWindow nativeWindow, UINT64& titleStart) noexcept
{
    // Writer bounds refer to the native resource, while XMem is queried in guest VA space.
    if (nativeWindow.end - binding.nativeBaseOffset > UINT64_MAX - binding.baseAddress) return E_INVALIDARG;
    titleStart = binding.baseAddress + (nativeWindow.begin - binding.nativeBaseOffset);
    return S_OK;
}

bool OverlapsComputeAliasWriter(const ComputeBufferAliasWriter& writer, UINT64 begin, UINT64 end) noexcept
{
    if (writer.begin >= writer.end) return false;
    if (writer.begin < end && begin < writer.end) return true;
    const auto tiles = GetWritableBufferTileLayout(*writer.resource);
    return tiles && tiles->OverlapsStorage(begin, end, writer.begin, writer.end);
}

struct ComputeAliasSnapshot {
    struct WriterBindings {
        size_t begin = 0u;
        size_t size = 0u;
        AliasWriteWindow window{};
        bool hasOtherBindings = false;
    };
    const BufferAliasReadView& registry;
    std::vector<WriterBindings> writerBindings;
    std::vector<ScarlettResourceAddressRegistry::SpanMetadata> bindings;
    std::vector<XMemCompatPhysicalAliasSlice> slices;
    std::vector<XMemCompatPhysicalAliasSpan> spans;

    HRESULT Capture(std::span<const ComputeBufferAliasWriter> writers)
    {
        if (writers.size() > UINT32_MAX) return E_OUTOFMEMORY;
        writerBindings.resize(writers.size());
        std::vector<XMemCompatPhysicalAliasQuery> queries;
        std::vector<ScarlettResourceAddressRegistry::SpanMetadata> sourceBindings;
        for (size_t i = 0u; i < writers.size(); ++i) {
            const auto* source = writers[i].resource;
            const auto previous = writers.first(i);
            if (!source || std::any_of(previous.begin(), previous.end(),
                    [source](const auto& prior) { return prior.resource == source; })) continue;
            const HRESULT hr = registry.CollectBufferMetadataByNative(source, sourceBindings);
            if (FAILED(hr)) return hr;
            auto& range = writerBindings[i];
            range.begin = bindings.size();
            range.window = GetAliasWriteWindow(writers.subspan(i), source);
            // A binding clipped out of the source window can still be a peer.
            range.hasOtherBindings = sourceBindings.size() > 1u;
            for (const auto& meta : sourceBindings) {
                const UINT64 bytes = BufferAliasSourceWidth(meta);
                const auto queryWindow = range.window.ClipTo(meta.nativeBaseOffset, bytes);
                if (queryWindow.Empty()) continue;
                UINT64 titleStart = 0ull;
                const HRESULT rangeHr = GetBufferAliasTitleStart(meta, queryWindow, titleStart);
                if (FAILED(rangeHr)) return rangeHr;
                if (queries.size() == UINT32_MAX) return E_OUTOFMEMORY;
                bindings.push_back(meta);
                queries.push_back({titleStart,
                    static_cast<SIZE_T>(queryWindow.end - queryWindow.begin)});
                ++range.size;
            }
        }
        slices.resize(queries.size());
        if (queries.empty()) return S_OK;

        // The caller already owns the registry read view. XMem captures every
        // source under one mapping/physical read lock, in registry→XMem order.
        const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanQueryTicks);
        const HMODULE module = GetModuleHandleW(L"xmem.dll");
        if (!module) return S_OK;
        const auto query = reinterpret_cast<decltype(&XMemCompatQueryPhysicalAliasesBatch)>(
            GetProcAddress(module, "XMemCompatQueryPhysicalAliasesBatch"));
        if (!query) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);

        UINT32 required = 0u;
        UINT64 generation = 0ull;
        for (unsigned attempt = 0u; attempt < 3u; ++attempt) {
            if (query(queries.data(), static_cast<UINT32>(queries.size()), spans.data(),
                    static_cast<UINT32>(spans.size()), slices.data(), &required, &generation)) {
                if (generation == 0ull || required > spans.size()) return E_UNEXPECTED;
                spans.resize(required);
                for (size_t i = 0u; i < slices.size(); ++i) {
                    const auto slice = slices[i];
                    if (slice.firstSpan > required || slice.spanCount > required - slice.firstSpan) {
                        return E_UNEXPECTED;
                    }
                    const UINT64 bytes = queries[i].totalBytes;
                    for (const auto& span : std::span{spans}.subspan(slice.firstSpan, slice.spanCount)) {
                        if (span.sourceOffset >= bytes || span.bytes == 0ull ||
                            span.bytes > bytes - span.sourceOffset || span.aliasVa < 0x10000ull ||
                            span.bytes > UINT64_MAX - span.aliasVa) return E_UNEXPECTED;
                    }
                }
                return S_OK;
            }
            if (generation == 0ull || required <= spans.size()) return E_FAIL;
            spans.resize(required);
        }
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    std::span<const ScarlettResourceAddressRegistry::SpanMetadata> BindingsForWriter(size_t index) const noexcept
    {
        const auto range = writerBindings[index];
        return std::span{bindings}.subspan(range.begin, range.size);
    }

    std::span<const XMemCompatPhysicalAliasSpan> SpansForBinding(
        size_t writerIndex, size_t bindingIndex) const noexcept
    {
        const size_t query = writerBindings[writerIndex].begin + bindingIndex;
        const auto slice = slices[query];
        return std::span{spans}.subspan(slice.firstSpan, slice.spanCount);
    }
};

HRESULT BuildComputeUavAliasPlan(
    ScarlettCommandList* list, CommandListCoreSideState* side, SelectiveUavTlsCaches& tls,
    UINT64 bufMutEpoch, UINT64 curXmemMapGen, std::span<const ComputeBufferAliasWriter> writers,
    std::vector<ComputeBufferAliasCopy>& copies, ComputeBufferAliasFailure& failure,
    const ComputeAliasSnapshot* snapshot = nullptr)
{
    auto& registry = *list->resourceRegistry;
    const UINT64 recGen = list->recordingGeneration;
    const UINT64 prefixCount = static_cast<UINT64>(list->recordingPrefixes.size());
    const UINT64 sideDestroyEpoch = g_sideStateDestroyEpoch.load(std::memory_order_acquire);

    for (size_t i = 0; i < writers.size(); ++i) {
        const auto& current = writers[i];
        auto* const source = current.resource;
        const auto previousWriters = writers.first(i);
        const auto shadowConflict = std::find_if(previousWriters.begin(), previousWriters.end(),
                [&](const ComputeBufferAliasWriter& other) {
                    return source && other.resource == source && other.shadow != current.shadow &&
                        current.begin < current.end && OverlapsComputeAliasWriter(other, current.begin, current.end);
                });
        if (shadowConflict != previousWriters.end()) {
            // Separate UAV shadow copy-backs can conflict even when they land on
            // the same native resource and the registry reports no alias peers.
            failure = {"shadow-overlap", current, *shadowConflict};
            return DXGI_ERROR_UNSUPPORTED;
        }
        const auto matchesSource = [source](const ComputeBufferAliasWriter& writer) noexcept {
            return writer.resource == source;
        };
        if (!source || std::any_of(previousWriters.begin(), previousWriters.end(), matchesSource) ||
            (!snapshot && tls.crossAliasSkipCache.Contains(
                list, source, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen))) {
            continue;
        }
        const auto window = snapshot ? snapshot->writerBindings[i].window
                                     : GetAliasWriteWindow(writers.subspan(i), source);
        if (window.Empty()) continue;
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        const auto noAliasForList = [&](bool checkEpochs) noexcept {
            if (!snapshot) {
                tls.crossAliasSkipCache.Insert(
                    list, source, recGen, prefixCount, bufMutEpoch, sideDestroyEpoch, curXmemMapGen, checkEpochs);
            }
        };
        std::vector<ScarlettResourceAddressRegistry::SpanMetadata> multipleBindings;
        std::span<const ScarlettResourceAddressRegistry::SpanMetadata> sourceBindings;
        if (snapshot) {
            sourceBindings = snapshot->BindingsForWriter(i);
        } else if (registry.TryPeekByNativeMetadata(source, meta)) {
            if (meta.hasOtherNativeBindings) {
                const HRESULT hr = registry.CollectBufferMetadataByNative(source, multipleBindings);
                if (FAILED(hr)) {
                    failure = {"collect-source-bindings", current};
                    return hr;
                }
                std::erase_if(multipleBindings, [](const auto& binding) {
                    return BufferAliasSourceWidth(binding) == 0ull;
                });
                sourceBindings = std::span{multipleBindings};
            } else if (BufferAliasSourceWidth(meta)) {
                sourceBindings = std::span{&meta, 1u};
            }
        }
        if (sourceBindings.empty()) {
            noAliasForList(true);
            continue;
        }

        std::vector<BufferAliasTarget> targets;
        // A newest-token cache entry only represents the complete source when
        // it is the resource's sole registration.
        const bool cacheable = !snapshot && !meta.hasOtherNativeBindings;
        const bool coversAllBindings = std::all_of(sourceBindings.begin(), sourceBindings.end(),
            [&](const auto& binding) {
                return window.Covers(binding.nativeBaseOffset, BufferAliasSourceWidth(binding));
            });
        const auto* cacheHit = cacheable ? tls.bufferAliasMetaCache.Lookup(
            source, meta.token, bufMutEpoch, curXmemMapGen) : nullptr;
        const auto boundedWindow = cacheable && !coversAllBindings
            ? window.ClipTo(meta.nativeBaseOffset, BufferAliasSourceWidth(meta)) : AliasWriteWindow{};
        if (!cacheHit && !boundedWindow.Empty() &&
            tls.bufferAliasMetaCache.Lookup(source, meta.token, bufMutEpoch, curXmemMapGen, boundedWindow)) {
            if (IsPhaseProfileEnabledFast()) {
                g_selectiveUavProf.aliasPlanBoundedNoAliasHits.fetch_add(1ull, std::memory_order_relaxed);
            }
            continue;
        }
        if (cacheHit) {
            if (cacheHit->status == BufferAliasMetaCache::kNoAlias) {
                noAliasForList(true);
                continue;
            }
            pc_compat::ScarlettResourceAddressRegistry::ResolvedEntry dst{};
            if (cacheHit->status == BufferAliasMetaCache::kHasAlias && cacheHit->dstNativeRaw &&
                registry.ResolveByNative(cacheHit->dstNativeRaw, dst) && dst.native.Get() == cacheHit->dstNativeRaw &&
                dst.token == cacheHit->dstToken && dst.baseAddress == cacheHit->dstBaseAddr &&
                dst.backingBytes == cacheHit->dstBackingBytes) {
                targets.push_back({std::move(dst), cacheHit->srcOff, cacheHit->dstOff, cacheHit->ovBytes});
            }
        }
        const bool resolvedFromCache = !targets.empty();
        if (!resolvedFromCache) {
            // Intersections on the same native resource may refer to the
            // same byte through one or more virtual mappings.
            const bool hasOtherBindings = snapshot ? snapshot->writerBindings[i].hasOtherBindings
                                                   : meta.hasOtherNativeBindings;
            const auto* const excluded = hasOtherBindings ? nullptr : source;
            for (size_t j = 0u; j < sourceBindings.size(); ++j) {
                const auto& binding = sourceBindings[j];
                const auto queryWindow = window.ClipTo(binding.nativeBaseOffset, BufferAliasSourceWidth(binding));
                if (queryWindow.Empty()) continue;
                UINT64 titleStart = 0ull;
                const HRESULT rangeHr = GetBufferAliasTitleStart(binding, queryWindow, titleStart);
                if (FAILED(rangeHr)) {
                    failure = {"collect-targets", current};
                    return rangeHr;
                }
                const HRESULT collectHr = snapshot
                    ? ResolveBufferAliasTargets(registry, &snapshot->registry, titleStart, queryWindow,
                        excluded, snapshot->SpansForBinding(i, j), targets)
                    : CollectBufferAliasTargets(registry, titleStart, queryWindow,
                        excluded, bufMutEpoch, curXmemMapGen, tls.aliasScratch, targets);
                if (FAILED(collectHr)) {
                    failure = {"collect-targets", current};
                    return collectHr;
                }
            }
            MergeEquivalentBufferAliasTargets(targets);
        }
        // Reuse a negative result only for the identical clipped window.
        // Positive results and the per-list skip still require full coverage.
        if (cacheable && !resolvedFromCache && (coversAllBindings || !boundedWindow.Empty())) {
            BufferAliasMetaCache::Entry cached{};
            cached.srcNative = source;
            cached.srcToken = meta.token;
            cached.bufMutEpoch = bufMutEpoch;
            cached.xmemMapGen = curXmemMapGen;
            if (targets.empty()) {
                cached.status = BufferAliasMetaCache::kNoAlias;
                if (!coversAllBindings) cached.window = boundedWindow;
                tls.bufferAliasMetaCache.Insert(cached);
                if (coversAllBindings) noAliasForList(true);
                continue;
            }
            if (coversAllBindings && targets.size() == 1u) {
                const auto& target = targets.front();
                cached.status = BufferAliasMetaCache::kHasAlias;
                cached.dstNativeRaw = target.resolved.native.Get();
                cached.dstBaseAddr = target.resolved.baseAddress;
                cached.dstBackingBytes = target.resolved.backingBytes;
                cached.dstToken = target.resolved.token;
                cached.srcOff = target.srcOff;
                cached.dstOff = target.dstOff;
                cached.ovBytes = target.ovBytes;
                tls.bufferAliasMetaCache.Insert(cached);
            }
        }

        if (targets.empty()) {
            if (coversAllBindings) noAliasForList(true);
            continue;
        }
        const auto sourceHeapClass = QueryHeapTransitionClassCached(source, side);
        if (sourceHeapClass == HeapTransitionClass::Readback || sourceHeapClass == HeapTransitionClass::Unknown) {
            noAliasForList(false);
            continue;
        }
        for (const auto& target : targets) {
            auto* const destination = target.resolved.native.Get();
            if (!destination || !target.ovBytes ||
                (source == destination && target.srcOff == target.dstOff)) continue;
            const auto& dstDesc = target.resolved.desc;
            const UINT64 sourceWidth = sourceBindings.front().desc.Width;
            if (dstDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
                (dstDesc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0u ||
                target.srcOff >= sourceWidth || target.dstOff >= dstDesc.Width) {
                continue;
            }
            const UINT64 overlapBytes = (std::min)({target.ovBytes, sourceWidth - target.srcOff,
                                                   dstDesc.Width - target.dstOff});
            const auto tiles = source == destination ? GetWritableBufferTileLayout(*source) : nullptr;
            // Once the complete target is proven to alias the same storage,
            // every writer's intersection with that target does as well.
            if (tiles && tiles->MapsSameStorage(target.srcOff, target.dstOff, overlapBytes)) continue;
            for (const auto& writer : writers.subspan(i)) {
                if (!matchesSource(writer)) continue;
                const UINT64 begin = (std::max)(writer.begin, target.srcOff);
                const UINT64 end = (std::min)(writer.end, target.srcOff + overlapBytes);
                if (begin >= end) continue;
                const UINT64 dstBegin = target.dstOff + (begin - target.srcOff);
                const UINT64 dstEnd = dstBegin + (end - begin);
                if (source == destination) {
                    // The enclosing range can span an unwritten hole with a
                    // different mapping. Check the actual writer in that case.
                    if (tiles && tiles->MapsSameStorage(begin, dstBegin, end - begin)) continue;
                    // Different storage for the same guest bytes cannot be
                    // made coherent inside this dispatch by a later copy.
                    failure = {"same-native-offset-conflict", {source, begin, end, writer.shadow},
                               {destination, dstBegin, dstEnd}};
                    return DXGI_ERROR_UNSUPPORTED;
                }

                // Distinct writable GPU images have no shared memory ordering.
                // A view is only a bound on possible writes, so any intersection
                // makes last-writer selection after the dispatch unknowable.
                const auto competingWriter = std::find_if(writers.begin(), writers.end(),
                    [&](const ComputeBufferAliasWriter& other) {
                        return other.resource == destination && OverlapsComputeAliasWriter(other, dstBegin, dstEnd);
                    });
                if (competingWriter != writers.end()) {
                    failure = {"destination-writer", {source, begin, end, writer.shadow}, *competingWriter};
                    return DXGI_ERROR_UNSUPPORTED;
                }
                if (!CanTransitionCommonCopyResource(destination, side)) continue;

                bool duplicate = false;
                for (const auto& copy : copies) {
                    if (copy.destination.Get() != destination) continue;
                    const UINT64 copyEnd = copy.dstOffset + copy.bytes;
                    if (copy.dstOffset >= dstEnd || dstBegin >= copyEnd) continue;
                    const UINT64 shared = (std::max)(copy.dstOffset, dstBegin);
                    if (copy.source != source ||
                        copy.srcOffset + (shared - copy.dstOffset) != begin + (shared - dstBegin)) {
                        failure = {"copy-overlap", {source, begin, end, writer.shadow},
                                   {copy.source, copy.srcOffset, copy.srcOffset + copy.bytes}};
                        return DXGI_ERROR_UNSUPPORTED;
                    }
                    duplicate |= copy.dstOffset <= dstBegin && dstEnd <= copyEnd;
                }
                if (!duplicate) {
                    if (!copies.empty()) {
                        auto& previous = copies.back();
                        const UINT64 previousEnd = previous.dstOffset + previous.bytes;
                        // Adjacent copies from the same source preserve their
                        // meaning when their source-to-destination offsets agree.
                        if (previous.source == source && previous.destination.Get() == destination &&
                            previous.dstOffset - previous.srcOffset == dstBegin - begin &&
                            dstBegin <= previousEnd && previous.dstOffset <= dstEnd) {
                            previous.srcOffset = (std::min)(previous.srcOffset, begin);
                            previous.dstOffset = (std::min)(previous.dstOffset, dstBegin);
                            previous.bytes = (std::max)(previousEnd, dstEnd) - previous.dstOffset;
                            continue;
                        }
                    }
                    copies.push_back({source, target.resolved.native, begin, dstBegin, end - begin});
                }
            }
        }
    }
    return S_OK;
}

struct ComputeAliasSnapshotPlan {
    ScarlettCommandList* list;
    CommandListCoreSideState* side;
    SelectiveUavTlsCaches& tls;
    std::span<const ComputeBufferAliasWriter> writers;
    std::vector<ComputeBufferAliasCopy>& copies;
    ComputeBufferAliasFailure& failure;

    static HRESULT Build(const BufferAliasReadView& registry, void* context) noexcept
    try
    {
        auto& plan = *static_cast<ComputeAliasSnapshotPlan*>(context);
        ComputeAliasSnapshot snapshot{registry};
        const HRESULT hr = snapshot.Capture(plan.writers);
        if (FAILED(hr)) {
            plan.failure = {"capture-snapshot"};
            return hr;
        }
        return BuildComputeUavAliasPlan(plan.list, plan.side, plan.tls, 0ull, 0ull,
            plan.writers, plan.copies, plan.failure, &snapshot);
    }
    catch (...) {
        static_cast<ComputeAliasSnapshotPlan*>(context)->failure = {"allocate-snapshot"};
        return E_OUTOFMEMORY;
    }
};

} // namespace

HRESULT PrepareComputeUavCrossAliasCopies(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasWriter> writers,
    std::vector<ComputeBufferAliasCopy>& copies, ComputeBufferAliasFailure* failure) noexcept
try
{
    copies.clear();
    if (failure) *failure = {};
    if (!list || list->closed || !list->desktop || !list->resourceRegistry || writers.empty()) {
        return S_OK;
    }
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasPlanTicks);
    CommandListCoreSideState* const side = FindSideState(list);
    if ((side && side->hasListType ? side->listType : list->desktop->GetType()) ==
            D3D12_COMMAND_LIST_TYPE_BUNDLE) {
        return S_OK;
    }

    auto* const tls = GetSelectiveUavTlsCaches();
    if (!tls) {
        if (failure) *failure = {"allocate-scratch"};
        return E_OUTOFMEMORY;
    }
    auto& registry = *list->resourceRegistry;
    constexpr HRESULT kSnapshotChanged = HRESULT_FROM_WIN32(ERROR_RETRY);
    constexpr unsigned kOptimisticAttempts = 2u;
    HRESULT hr = S_OK;
    ComputeBufferAliasFailure detail{};
    // The common path uses generation-keyed caches. Discard the whole plan,
    // including conflicts, if either generation changes during its construction.
    for (unsigned attempt = 0u; attempt < kOptimisticAttempts; ++attempt) {
        const UINT64 bufferEpoch = registry.BufferMutationEpoch();
        const auto mappingGeneration = TryGetStableAliasMappingGeneration();
        if ((bufferEpoch & 1ull) != 0ull || !mappingGeneration) {
            detail = {mappingGeneration ? "registry-writing" : "mapping-unstable"};
            hr = kSnapshotChanged;
        } else {
            hr = BuildComputeUavAliasPlan(list, side, *tls, bufferEpoch, *mappingGeneration, writers, copies, detail);
        }
        if (SUCCEEDED(hr) || hr == DXGI_ERROR_UNSUPPORTED) {
            const bool registryChanged = registry.BufferMutationEpoch() != bufferEpoch;
            const bool mappingChanged = TryGetStableAliasMappingGeneration() != mappingGeneration;
            if (registryChanged || mappingChanged) {
                detail = {registryChanged ? "registry-changed" : "mapping-changed"};
                hr = kSnapshotChanged;
            }
        }
        if (hr != kSnapshotChanged) break;
        copies.clear();
        if (attempt + 1u < kOptimisticAttempts) {
            g_selectiveUavProf.aliasPlanRetries.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (hr == kSnapshotChanged) {
        // Streaming unrelated textures or buffers can advance the global epochs
        // continuously. Capture under a scoped registry read view instead of
        // waiting for both epochs to become idle.
        const AliasPropagationTimer snapshotTimer(g_selectiveUavProf.aliasPlanSnapshotTicks);
        ComputeAliasSnapshotPlan plan{list, side, *tls, writers, copies, detail};
        g_selectiveUavProf.aliasPlanSnapshots.fetch_add(1ull, std::memory_order_relaxed);
        hr = registry.WithBufferAliasReadView(&ComputeAliasSnapshotPlan::Build, &plan);
    }
    if (FAILED(hr)) {
        copies.clear();
        if (failure) *failure = detail;
        return hr;
    }

    for (const auto& copy : copies) {
        if (!list->computeRecording.RetainExternalObject(copy.source) ||
            !list->computeRecording.RetainExternalObject(copy.destination.Get())) {
            if (failure) *failure = {"retain-backing"};
            copies.clear();
            return E_OUTOFMEMORY;
        }
    }
    return S_OK;
}
catch (...) {
    copies.clear();
    if (failure) *failure = {"allocate-plan"};
    return E_OUTOFMEMORY;
}

void PropagateSelectiveComputeUavCrossAliases(
    ScarlettCommandList* list, std::span<const ComputeBufferAliasCopy> copies) noexcept
{
    if (copies.empty()) return;
    const AliasPropagationTimer timer(g_selectiveUavProf.aliasCopyTicks);
    CommandListCoreSideState* const side = FindSideState(list);
    if (side) FlushPendingBarriersLocked(list, *side);

    ID3D12Resource* previousSource = nullptr;
    UINT64 copiedBytes = 0ull;
    UINT64 copyGroups = 0ull;
    for (size_t first = 0u; first < copies.size();) {
        auto* const source = copies[first].source;
        auto* const destination = copies[first].destination.Get();
        if (source != previousSource &&
            (source->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0u) {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = source;
            list->desktop->ResourceBarrier(1u, &uav);
        }
        previousSource = source;
        CommonCopyBarrierContext barriers{};
        barriers.AddTransition(
            source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_SOURCE, side,
            list->computeRecording.UmaPoolStateBeforeCopy(source));
        barriers.AddTransition(
            destination, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, side,
            list->computeRecording.UmaPoolStateBeforeCopy(destination));
        CommonCopyBarrierContext::PreSync(list->desktop.Get(), source, true, &barriers);
        // Keep both states across consecutive ranges of the same ordered pair.
        // No copy is moved across a read or write to another backing.
        size_t next = first;
        do {
            const auto& copy = copies[next++];
            list->desktop->CopyBufferRegion(destination, copy.dstOffset, source, copy.srcOffset, copy.bytes);
            copiedBytes += copy.bytes;
        } while (next < copies.size() && copies[next].source == source && copies[next].destination.Get() == destination);
        barriers.Restore(list->desktop.Get());
        // Publish exactly the bytes covered by the recorded copies.
        for (const auto& copy : copies.subspan(first, next - first)) {
            pc_compat::GpuWrittenResourceTracker::Instance().MarkWritten(
                destination, copy.dstOffset, copy.dstOffset + copy.bytes);
        }
        // The command list invalidates the affected resource's live indirect
        // inputs once, after recording every copy in this transition group.
        list->NotifyIndirectClampBarrierOrWrite(destination);
        ++copyGroups;
        first = next;
    }
    g_selectiveUavProf.aliasCopies.fetch_add(copies.size(), std::memory_order_relaxed);
    g_selectiveUavProf.aliasCopyBytes.fetch_add(copiedBytes, std::memory_order_relaxed);
    g_selectiveUavProf.aliasCopyGroups.fetch_add(copyGroups, std::memory_order_relaxed);
}

bool FormatSelectiveUavReadbackProfile(char* outBuf, size_t outBufBytes, double msPerTick) noexcept
{
    if (!outBuf || outBufBytes == 0u) {
        return false;
    }
    const auto loadMs = [&](const auto& ticks) noexcept -> double {
        return static_cast<double>(ticks.load(std::memory_order_relaxed)) * msPerTick;
    };
    const auto loadCount = [](const auto& counter) noexcept -> unsigned long long {
        return static_cast<unsigned long long>(counter.load(std::memory_order_relaxed));
    };
    const double aliasPlanMs = loadMs(g_selectiveUavProf.aliasPlanTicks);
    const double aliasCopyMs = loadMs(g_selectiveUavProf.aliasCopyTicks);
    const int n = std::snprintf(
        outBuf, outBufBytes,
        "[pc_compat][uav_rb_prof] prep=%.2fms(meta=%.2f acc=%.2f cap=%.2f stg=%.2f rec=%.2f) "
        "alias=%.2fms queued=%llu tplHit=%llu fastConfirm=%llu gpuOptSkip=%llu "
        "accFail=%llu capFail=%llu bdgSkip=%llu slabNew=%llu aliasCopies=%llu "
        "aliasPlanRetries=%llu aliasPlanSnapshots=%llu aliasPlanMs=%.2f aliasRecordMs=%.2f "
        "aliasCopyBytes=%llu aliasCopyGroups=%llu oneShot=%llu "
        "aliasPlanQueryMs=%.2f aliasPlanResolveMs=%.2f aliasPlanSnapshotMs=%.2f "
        // Bounded times are nested under prep. Each subphase counts its own attempts.
        "bounded=%llu(%.2fms) boundedMeta=%llu(%.2fms) boundedCoverage=%llu(%.2fms) "
        "boundedProbe=%llu(%.2fms) boundedAlias=%llu(%.2fms) boundedValidate=%llu(%.2fms) "
        "boundedStageRecord=%llu(%.2fms) aliasPlanBoundedNoAliasHits=%llu\n",
        loadMs(g_selectiveUavProf.prepTicks),
        loadMs(g_selectiveUavProf.metaTicks),
        loadMs(g_selectiveUavProf.accessTicks),
        loadMs(g_selectiveUavProf.captureTicks),
        loadMs(g_selectiveUavProf.stageTicks),
        loadMs(g_selectiveUavProf.recordTicks),
        aliasPlanMs + aliasCopyMs,
        static_cast<unsigned long long>(g_selectiveUavProf.queued.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.tplHit.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.fastConfirm.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.gpuOptSkip.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.accFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.capFail.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.budgetSkip.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(SmallReadbackStagingPool::Instance().SlabCreateCount()),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopies.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasPlanRetries.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasPlanSnapshots.load(std::memory_order_relaxed)),
        aliasPlanMs, aliasCopyMs,
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopyBytes.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(g_selectiveUavProf.aliasCopyGroups.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(SmallReadbackStagingPool::Instance().OneShotFallbackCount()),
        loadMs(g_selectiveUavProf.aliasPlanQueryTicks),
        loadMs(g_selectiveUavProf.aliasPlanResolveTicks),
        loadMs(g_selectiveUavProf.aliasPlanSnapshotTicks),
        loadCount(g_selectiveUavProf.boundedCalls), loadMs(g_selectiveUavProf.boundedTicks),
        loadCount(g_selectiveUavProf.boundedMetadataCalls), loadMs(g_selectiveUavProf.boundedMetadataTicks),
        loadCount(g_selectiveUavProf.boundedCoverageCalls), loadMs(g_selectiveUavProf.boundedCoverageTicks),
        loadCount(g_selectiveUavProf.boundedProbeCalls), loadMs(g_selectiveUavProf.boundedProbeTicks),
        loadCount(g_selectiveUavProf.boundedAliasCalls), loadMs(g_selectiveUavProf.boundedAliasTicks),
        loadCount(g_selectiveUavProf.boundedValidateCalls), loadMs(g_selectiveUavProf.boundedValidateTicks),
        loadCount(g_selectiveUavProf.boundedStageRecordCalls), loadMs(g_selectiveUavProf.boundedStageRecordTicks),
        loadCount(g_selectiveUavProf.aliasPlanBoundedNoAliasHits));
    return n > 0;
}

namespace copy_detail {

void PrepareTransfers(ScarlettCommandList* self) noexcept
{
    PrepareWorkAndMarkDirty(self, kDirtyTransfers);
}

void* SideStateFor(const ScarlettCommandList* list) noexcept
{
    return FindSideState(list);
}

void FlushPendingBarriers(ScarlettCommandList* self, void* side) noexcept
{
    if (side) {
        FlushPendingBarriersLocked(self, *static_cast<CommandListCoreSideState*>(side));
    }
}

D3D12_COMMAND_LIST_TYPE CachedListType(ScarlettCommandList* self) noexcept
{
    return GetCachedListType(self);
}

bool IsUploadOrReadbackHeap(ID3D12Resource* resource, void* side) noexcept
{
    return IsUploadOrReadbackHeapResource(resource, static_cast<CommandListCoreSideState*>(side));
}

bool IsBufferCached(ID3D12Resource* resource, void* side) noexcept
{
    return IsBufferResourceCached(resource, static_cast<CommandListCoreSideState*>(side));
}

bool HasClearRestoreTag(ID3D12Resource* resource, void* side) noexcept
{
    return HasClearRestoreCommonTag(resource, static_cast<CommandListCoreSideState*>(side));
}

bool CanTransitionCopyResource(ID3D12Resource* resource, void* side) noexcept
{
    return CanTransitionCommonCopyResource(resource, static_cast<CommandListCoreSideState*>(side));
}

UINT MaxTextureSubresources(const D3D12_RESOURCE_DESC& desc) noexcept
{
    return ComputeMaxTextureSubresources(desc);
}

void RetainTransferResource(std::vector<ComPtr<ID3D12Resource>>& retained, ID3D12Resource* resource) noexcept
{
    RetainTransferResourceDedup(retained, resource);
}

bool TryCopyUmaBufferFromCpu(
    ScarlettCommandList* self,
    void* side,
    ScarlettResource* dstProxy,
    const ScarlettResource::NativeBufferBinding& dstBinding,
    UINT64 destOffset,
    ScarlettResource* srcProxy,
    const ScarlettResource::NativeBufferBinding& srcBinding,
    UINT64 sourceOffset,
    UINT64 bytes,
    HRESULT& outHr) noexcept
{
    return TryCopyUmaBufferFromCpuSource(
        self, static_cast<CommandListCoreSideState*>(side),
        dstProxy, dstBinding, destOffset, srcProxy, srcBinding, sourceOffset, bytes, outHr);
}

bool TryRecordPlacedReadback(
    ScarlettCommandList* list,
    void* side,
    const D3D12_TEXTURE_COPY_LOCATION& destination,
    UINT dstX,
    UINT dstY,
    UINT dstZ,
    const D3D12_TEXTURE_COPY_LOCATION& source,
    const D3D12_BOX* sourceBox,
    HRESULT& hr) noexcept
{
    return TryRecordPlacedBufferReadback(
        list, static_cast<CommandListCoreSideState*>(side),
        destination, dstX, dstY, dstZ, source, sourceBox, hr);
}

bool TryStageUmaPlacedTexture(
    ScarlettCommandList* self,
    const D3D12_TEXTURE_COPY_LOCATION& rawSrcLoc,
    D3D12_TEXTURE_COPY_LOCATION& outStagedLoc,
    ComPtr<ID3D12Resource>& outStagingKeepAlive,
    UINT64 checkedProjectedSpan) noexcept
{
    return TryStageUmaPlacedTextureSource(self, rawSrcLoc, outStagedLoc, outStagingKeepAlive, checkedProjectedSpan);
}

void TryQueueBufferReadback(
    ScarlettCommandList* self,
    void* side,
    ID3D12Resource* rawDest,
    ID3D12Resource* dstNative,
    UINT64 dstOffset,
    UINT64 dstGpuOffset,
    UINT64 copyBytes,
    const std::shared_ptr<const PredicatedBufferCopyResult>& predicateResult) noexcept
{
    auto* const state = static_cast<CommandListCoreSideState*>(side);
    TryQueueBufferCpuReadback(self, state, rawDest, dstNative, dstOffset, dstGpuOffset, copyBytes,
        {.predicatedCopy = state && state->predicationBuffer, .predicateResult = predicateResult});
}

bool MirrorUmaCpuToCpu(
    UINT64 rawDstBase, UINT64 dstOffset, UINT64 rawSrcBase, UINT64 srcOffset, UINT64 bytes) noexcept
{
    return MirrorScarlettUmaCpuToCpu(rawDstBase, dstOffset, rawSrcBase, srcOffset, bytes);
}

void NoteBufGpuSrc() noexcept
{
    g_umaCopySyncTelemetry.bufGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteTexSubSrc() noexcept
{
    g_umaCopySyncTelemetry.texSubSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteTexGpuSrc() noexcept
{
    g_umaCopySyncTelemetry.texGpuSrc.fetch_add(1ull, std::memory_order_relaxed);
}

void NoteCopyMem() noexcept
{
    cmdlist_telemetry::IncCopyMem();
}

bool HotDebugTraceEnabled() noexcept
{
    return ShouldEmitHotDebugTrace();
}

} // namespace copy_detail

namespace cmdlist3d::uma_internal {

UINT64 TrimIdleCmdListStagingPools(UINT64 targetUploadBytes, UINT64 targetReadbackBytes) noexcept
{
    const UINT64 freedUpload = UmaCopyStagingPool::Instance().TrimIdle(targetUploadBytes);
    const UINT64 freedReadback = SmallReadbackStagingPool::Instance().TrimToBytes(targetReadbackBytes);
    return freedUpload + freedReadback;
}

void ReleaseCmdListStagingPoolsForDevice(ID3D12Device* device) noexcept
{
    if (!device) {
        return;
    }
    UmaCopyStagingPool::Instance().ReleaseForDevice(device);
    SmallReadbackStagingPool::Instance().ReleaseForDevice(device);
}

} // namespace cmdlist3d::uma_internal

} // namespace pc_compat::d3d12_internal
