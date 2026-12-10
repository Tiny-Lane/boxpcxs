#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "uma_access_summary.h"
#include "../../scarlett_descriptor_bridge.h"
#include "../../memory/scarlett_readback_ranges.h"
#include "../../memory/scarlett_writable_buffer_use.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace pc_compat {
class ScarlettResourceAddressRegistry;
class ScarlettWriteWatchJournal;
namespace scarlett_compute { class ComputeCommandRecording; }
namespace uma_upload { struct ConsumerResourceWaitFilter; }
} // namespace pc_compat

namespace pc_compat::d3d12_internal {

namespace uma_refresh_detail {
struct BufferSyncRecord;
} // namespace uma_refresh_detail

struct UmaBufferBinding {
    std::weak_ptr<const pc_compat::ScarlettResourceAddressRegistry> registry;
    UINT64 token = 0ull;
    UINT64 nativeBaseOffset = 0ull;
    bool isProjectedBuffer = false;

    [[nodiscard]] bool IsCurrent(ID3D12Resource* nativeBuffer) const noexcept;

    [[nodiscard]] bool operator==(const UmaBufferBinding& other) const noexcept
    {
        return token == other.token && nativeBaseOffset == other.nativeBaseOffset &&
            isProjectedBuffer == other.isProjectedBuffer &&
            !registry.owner_before(other.registry) && !other.registry.owner_before(registry);
    }
};

inline constexpr GUID kScarlettInPlaceBufferGuid = {
    0x4b53a1e9u, 0x72c4u, 0x4f90u, {0x9eu, 0x2bu, 0x8du, 0x6cu, 0x31u, 0xa0u, 0xf4u, 0x52u}
};
inline constexpr UINT32 kScarlettInPlaceBufferTag = 1u;

struct UmaBufferRefreshContext {
    // Optional desktop device; queried from nativeBuffer if null.
    ID3D12Device* device = nullptr;
    // Required when refreshing D3D12_HEAP_TYPE_DEFAULT buffers via CopyBufferRegion.
    // May be null when only CPU-mappable UPLOAD/GPU_UPLOAD buffers need refreshing.
    ID3D12GraphicsCommandList* cmdList = nullptr;
    // Command-list transfer keep-alive vector; required for DEFAULT-heap staging retention.
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* transferResources = nullptr;
    // The owner of an unpredicated inline recording supplies the title Copy journal.
    std::vector<WritableBufferOwnershipChange>* writableBufferOwnership = nullptr;
    // Optional for RefreshUmaBufferRange; required for registry-backed helpers.
    pc_compat::ScarlettResourceAddressRegistry* resourceRegistry = nullptr;
    // Optional shared write-watch journal; falls back to module-internal journal when null.
    pc_compat::ScarlettWriteWatchJournal* writeWatchJournal = nullptr;
    // Per-command-list memoization key (e.g. &list), unique list instance identity
    // (e.g. list.bindingIdentity to prevent ABA reuse on destroyed lists), memoization
    // generation (mix recordingGeneration with cpuCopyMutationEpoch so intra-list CPU mirror
    // mutations invalidate table memos), and pure recording generation (changes only on
    // command-list Reset; used by ListDeferredBucket so SRV refs, UAV writes, and intra-list
    // copies share one recording lifetime without wiping each other).
    const void* listKey = nullptr;
    UINT64 listIdentity = 0ull;
    UINT64 listGeneration = 0ull;
    UINT64 listRecordingGeneration = 0ull;
    // Monotonic frame index (1-based; 0 = unknown) used by per-buffer refresh tracking.
    UINT64 frameKey = 0ull;
    // Bypass per-list memoization and force write-watch / page-hash revalidation.
    bool forceRescan = false;
    // Optional flag set to true whenever a GPU CopyBufferRegion is recorded on cmdList.
    bool* outRecordedGpuCopy = nullptr;
    // Set true when nativeBuffer is backed by an in-place zero-copy heap (no hashing/staging).
    bool isInPlace = false;
    // When true (and UmaBufferLazyLandingEnabled()), defer initial page tracking and upload
    // until the buffer is referenced with a real command list (cmdList != nullptr).
    bool deferUntilReferenced = false;
    // Supplies intra-list buffer states left by translated compute dispatches.
    pc_compat::scarlett_compute::ComputeCommandRecording* computeRecording = nullptr;
    // Optional notification whenever CopyBufferRegion writes to a DEFAULT-heap destination buffer.
    void (*onGpuBufferCopy)(const void* listKey, ID3D12Resource* dstBuffer) noexcept = nullptr;
    // When true, DEFAULT-heap CopyBufferRegion commands are staged into the submit-time
    // prologue upload hub instead of recorded inline onto cmdList, ensuring visibility
    // across out-of-order multi-command-list and cross-queue submissions.
    bool deferGpuCopyToPrologue = false;
    // When true (submission-grouped Phase 7A mode), recording only tracks the referenced
    // (nativeBuffer, offset, end) span for listKey with O(1) dedup; all WriteWatch draining,
    // radix epoch checks, and staging execute once per ExecuteCommandLists submission batch
    // inside BuildSubmissionUmaPlan / ExecuteSubmissionUmaPlan.
    bool deferSyncToSubmit = false;
    // A UAV-capable indirect buffer already has a GPU writer. Only refresh if
    // XMem proves the entire upload footprint is GPU-read-only at submission.
    bool requireGpuReadOnlyUpload = false;
};

struct UmaSubmittedListKey {
    const void* listKey = nullptr;
    UINT64 listIdentity = 0ull;
    // Optional pure command-list recordingGeneration (0 matches any generation).
    UINT64 listGeneration = 0ull;
};

struct UmaBufferPrologueUpload {
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
    std::vector<Microsoft::WRL::ComPtr<IUnknown>> keepAliveRefs;
    std::vector<IUnknown*> keepAlive;
    std::vector<ID3D12Resource*> destinations;
    std::vector<WritableBufferOwnershipChange> writableBufferOwnership;
    UINT copyCount = 0u;
    UINT64 pendingTicket = 0ull;
};

enum class UmaBufferRefreshStatus : uint8_t {
    Disabled = 0,
    SkippedInvalid,
    SkippedReadbackHeap,
    SkippedGpuWritten,
    UpToDate,
    SyncedUploadHeap,
    SyncedDefaultHeap,
    Error,
    DeferredLazyLanding,
};

struct UmaBufferRefreshResult {
    UmaBufferRefreshStatus status = UmaBufferRefreshStatus::SkippedInvalid;
    bool recordedGpuCopy = false;

    [[nodiscard]] bool DidSync() const noexcept
    {
        return status == UmaBufferRefreshStatus::SyncedUploadHeap ||
               status == UmaBufferRefreshStatus::SyncedDefaultHeap;
    }
};

struct UmaBufferRefreshStats {
    UINT64 calls = 0ull;
    UINT64 uploadHeapSyncs = 0ull;
    UINT64 defaultHeapSyncs = 0ull;
    UINT64 uploadHeapBytes = 0ull;
    UINT64 defaultHeapBytes = 0ull;
    UINT64 writeWatchSkips = 0ull;
    UINT64 writeWatchDirty = 0ull;
    UINT64 hashSkips = 0ull;
    UINT64 memoSkips = 0ull;
    UINT64 listCacheHits = 0ull;
    UINT64 listCacheMisses = 0ull;
    UINT64 listCacheInserts = 0ull;
    UINT64 listSlotEvictions = 0ull;
    UINT64 tokenInspectHits = 0ull;
    UINT64 tokenInspectMisses = 0ull;
    UINT64 tokenInspectFillsKind1 = 0ull;
    UINT64 tokenInspectFillsKind2 = 0ull;
    UINT64 tokenInspectLifetimeInvalidations = 0ull;
    UINT64 tablePlanLocalProofHits = 0ull;
    UINT64 tablePlanLocalProofDisqualified = 0ull;
    UINT64 tablePlanLocalProofFailures = 0ull;
    UINT64 tlsThreadCount = 0ull;
    UINT64 tlsThreadPeakCount = 0ull;
    UINT64 gpuWrittenSkips = 0ull;
    UINT64 zeroPageSkips = 0ull;
    UINT64 gpuOnlySkips = 0ull;
    UINT64 roGuardCleanSkips = 0ull;
    UINT64 roGuardFaults = 0ull;
    UINT64 directStorageDirtyMarks = 0ull;
    UINT64 tableScans = 0ull;
    UINT64 tableBufferSrvsSeen = 0ull;
    UINT64 tableMemoHits = 0ull;
    UINT64 tableSrvDedup = 0ull;
    UINT64 tableRefreshSpans = 0ull;
    UINT64 bindlessHeapScans = 0ull;
    UINT64 bindlessBufferSrvsSeen = 0ull;
    UINT64 errors = 0ull;
    UINT64 lazyLandDeferred = 0ull;
    UINT64 lazyLandedBuffers = 0ull;
    UINT64 sharedLockHits = 0ull;
    UINT64 hashHotSubPages = 0ull;
    UINT64 hashFullNonStreamPages = 0ull;
    UINT64 hashFullStreamPages = 0ull;
    UINT64 profTblScanTicks = 0ull;
    UINT64 profRangeWwTicks = 0ull;
    UINT64 profRangeLoopTicks = 0ull;
    UINT64 profRangeHashTicks = 0ull;
    UINT64 profRangeUploadTicks = 0ull;
    UINT64 profWwCalls = 0ull;
    UINT64 wwDrainCalls = 0ull;
    UINT64 profRoArmCalls = 0ull;
    UINT64 summaryDedupHits = 0ull;
    UINT64 summaryFirstBinds = 0ull;
    UINT64 summaryZeroReadSkips = 0ull;
    UINT64 summaryFallbacks = 0ull;
    UINT64 summaryFbUnresolvedBufSrv = 0ull;
    UINT64 summaryFbForcedRescan = 0ull;
    UINT64 summaryFbRangeShort = 0ull;
    UINT64 summaryFbRegEpoch = 0ull;
    UINT64 summaryFbMirrorEpoch = 0ull;
    UINT64 summaryFbTlsCache = 0ull;
    UINT64 summaryFbInvalidContext = 0ull;
    UINT64 summaryFbBindingStale = 0ull;
    UINT64 summaryFbBackingExpired = 0ull;
    UINT64 summaryFbForgetOrReset = 0ull;
    UINT64 summarySpanRefreshFailed = 0ull;
    UINT64 summaryPlanHits = 0ull;
    UINT64 summaryPlanMisses = 0ull;
    UINT64 summaryPlanLocalProofHits = 0ull;
    UINT64 summaryPlanLocalProofDisqualified = 0ull;
    UINT64 summaryPlanLocalProofFailures = 0ull;
    UINT64 summaryDedupLocalProofHits = 0ull;
    UINT64 summaryDedupLocalProofDisqualified = 0ull;
    UINT64 tablePlanHits = 0ull;
    UINT64 tablePlanMisses = 0ull;
    UINT64 rootVaCacheHits = 0ull;
    UINT64 rootVaCacheMisses = 0ull;
    UINT64 attrDedupInvalidExternalWrite = 0ull;
    UINT64 attrDedupInvalidLocal = 0ull;
    UINT64 attrDedupInvalidUnrelated = 0ull;
    UINT64 attrPlanInvalidExternalWrite = 0ull;
    UINT64 attrPlanInvalidLocal = 0ull;
    UINT64 attrPlanInvalidUnrelated = 0ull;
    UINT64 attrListBindInvalidLocal = 0ull;
    UINT64 attrListBindInvalidUnrelated = 0ull;
    UINT64 attrRegRepeeksTotal = 0ull;
    UINT64 attrRegRepeeksUnrelated = 0ull;
    UINT64 attrPlanRescanBytes = 0ull;
    UINT64 attrUnrelatedRescanBytes = 0ull;
    UINT64 deferredRegistryRecordFailures = 0ull;
    UINT64 deferredRegistryCollectMismatches = 0ull;
};

// Environment gate: PC_COMPAT_UMA_BUFFER_REFRESH (default enabled; "0" disables).
[[nodiscard]] bool UmaBufferRefreshEnabled() noexcept;

// Environment gate: PC_COMPAT_UMA_LAND_LAZY (default enabled; "0" disables).
[[nodiscard]] bool UmaBufferLazyLandingEnabled() noexcept;

// Maximum refresh span for unsized root SRV bindings (PC_COMPAT_UMA_BUF_ROOT_SRV_MB, default 16 MiB).
[[nodiscard]] UINT64 UmaBufferRefreshRootSrvCapBytes() noexcept;

// Computes the exact [outOffset, outOffset + outBytes) byte range of a BUFFER SRV view,
// clamped to bufferWidth. Returns false for non-buffer views or empty/out-of-bounds ranges.
[[nodiscard]] bool ComputeBufferSrvByteRange(
    const D3D12_SHADER_RESOURCE_VIEW_DESC& srvDesc,
    UINT64 bufferWidth,
    UINT64& outOffset,
    UINT64& outBytes) noexcept;

// Refreshes window-relative [offsetBytes, offsetBytes + rangeBytes) from title UMA
// memory. A projected registration maps the window to nativeBaseOffset in nativeBuffer.
// - UPLOAD / GPU_UPLOAD / CPU-writable CUSTOM heaps: maps nativeBuffer and writes dirty pages
//   directly on CPU (zero command-list mutations or state transitions).
// - DEFAULT heaps: skips GPU-written slices tracked by GpuWrittenResourceTracker, stages only
//   dirty CPU-written slices into an upload block retained in ctx.transferResources, and records
//   COMMON -> COPY_DEST -> CopyBufferRegion -> COMMON on ctx.cmdList.
// Pass the registry token from the metadata lookup when deriving this range from a title view.
[[nodiscard]] UmaBufferRefreshResult RefreshUmaBufferRange(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleBaseAddr,
    UINT64 backingBytes,
    UINT64 offsetBytes,
    UINT64 rangeBytes,
    UINT64 bindingToken = 0ull,
    UINT64 nativeBaseOffset = 0ull,
    bool isProjectedBuffer = false) noexcept;

// Records an unpredicated inline upload of a verified CPU publication into an
// exact live title registration. titleAddress and nativeOffset both start at
// the first byte of payload. The caller establishes the publication order,
// flushes pending barriers, and retains the registration through submission.
// With no computeRecording, the destination must be in COMMON. The copy
// retains separate staging bytes for each recording and does not update the
// ordinary refresh cache. S_FALSE leaves the command list unchanged.
[[nodiscard]] HRESULT RecordExplicitCpuBufferUpload(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 bindingToken,
    UINT64 titleAddress,
    UINT64 nativeOffset,
    std::span<const std::byte> payload) noexcept;

// Finds the binding for both nativeBuffer and titleVa. Refreshes requestedBytes
// (or up to UmaBufferRefreshRootSrvCapBytes() when requestedBytes == 0) for
// mappings used by root SRVs, index/vertex buffers and indirect args.
[[nodiscard]] UmaBufferRefreshResult RefreshRegisteredUmaBufferAtVa(
    const UmaBufferRefreshContext& ctx,
    ID3D12Resource* nativeBuffer,
    UINT64 titleVa,
    UINT64 requestedBytes = 0ull,
    UINT64 expectedBindingToken = 0ull) noexcept;

inline constexpr UINT kMaxTableScanSlots = 512u;

constexpr UINT UmaTableScanLimit(UINT tableCount) noexcept
{
    if (tableCount > 1024u) return 256u;
    return tableCount < kMaxTableScanSlots ? tableCount : kMaxTableScanSlots;
}

// The digest and sorted SRV indices describe exactly scanLimit tokens in the
// caller's snapshot. A zero scanLimit means there is no hint.
struct PreScannedTableUmaHint {
    UINT scanLimit = 0u;
    UINT64 tokenDigestLo = 0ull;
    UINT64 tokenDigestHi = 0ull;
    std::span<const uint16_t> srvTokenIndices{};
};

// Exact SRV/LazySrv token-digest helpers shared with RefreshTranslatedTableUmaBuffers
// so table scanners can construct PreScannedTableUmaHint in a single pass.
inline void InitUmaSrvTokenDigest(
    UINT copiedCount, UINT scanLimit, UINT64& outLo, UINT64& outHi) noexcept
{
    outLo = 0xCBF29CE484222325ull ^ static_cast<UINT64>(copiedCount);
    outHi = 0x9E3779B97F4A7C15ull ^ (static_cast<UINT64>(scanLimit) << 16u);
}

inline void AccumulateUmaSrvTokenDigest(
    UINT slotIndex,
    const pc_compat::ScarlettDescriptorBridge::CpuMirrorToken& token,
    UINT64& ioLo,
    UINT64& ioHi) noexcept
{
    using Bridge = pc_compat::ScarlettDescriptorBridge;
    UINT64 w0 = 0ull;
    UINT64 w1 = 0ull;
    UINT64 w3 = 0ull;
    const uint32_t pendingContentId = static_cast<uint32_t>(token.view.reserved >> 32u);
    if (Bridge::IsPendingRawToken(token) && pendingContentId != 0u) {
        // Canonicalize interned PendingRaw SRVs by (kind, contentId, contentHash) so
        // transient staging heapId / slotIndex / localSeq churn does not thrash TableMemo.
        // Non-PendingRaw tokens always carry non-zero gen in bits [4..31], so keeping
        // bits [4..31] zero here keeps the two key spaces strictly disjoint.
        w0 = (static_cast<UINT64>(slotIndex) << 32u) | static_cast<UINT64>(token.kindAndGen & 0xFu);
        w1 = (static_cast<UINT64>(Bridge::kPendingRawRecordFlag) << 32u) |
             static_cast<UINT64>(pendingContentId);
        w3 = static_cast<UINT64>(pendingContentId);
    } else {
        w0 = (static_cast<UINT64>(slotIndex) << 32u) | static_cast<UINT64>(token.kindAndGen);
        w1 = (static_cast<UINT64>(token.view.recordId) << 32u) |
             static_cast<UINT64>(token.view.encodedStride);
        w3 = token.view.reserved;
    }
    ioLo = (ioLo ^ w0) * 0x100000001B3ull;
    ioLo = (ioLo ^ w1) * 0x100000001B3ull;
    ioLo = (ioLo ^ token.view.contentHash) * 0x100000001B3ull;
    ioLo = (ioLo ^ w3) * 0x100000001B3ull;
    ioHi = (ioHi ^ (w1 + 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
    ioHi = (ioHi ^ (token.view.contentHash ^ (w0 >> 17u))) * 0x94D049BB133111EBull;
}

inline void FinalizeUmaSrvTokenDigest(UINT64& ioLo, UINT64& ioHi) noexcept
{
    ioLo ^= ioLo >> 33u;
    ioLo *= 0xFF51AFD7ED558CCDull;
    ioLo ^= ioLo >> 33u;
    ioHi ^= ioHi >> 31u;
    ioHi *= 0xC4CEB9FE1A85EC53ull;
    ioHi ^= ioHi >> 31u;
}

// Incremental P02 UMA refresh driven directly by a P01 TableResourceAccessSummary.
// Returns true if handled cleanly (including O(1) per-list summaryId dedup or zero-read
// skip); returns false (fail-closed) when summary is null/unresolved/stale so the caller
// falls back to exact token scanning. relativeSlotStart selects the summary slot range
// [relativeSlotStart, relativeSlotStart + UmaTableScanLimit(refreshCount)); the default
// 0 keeps existing full-table calls unchanged, and any non-zero start bypasses the
// per-list summary dedup and the cross-list plan cache (both keyed for slot 0).
[[nodiscard]] bool TryRefreshTableUmaBuffersFromSummary(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount = nullptr,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease = nullptr,
    UINT relativeSlotStart = 0u) noexcept;

// Same entry point with a caller-certified initial mirror proof: when the
// proof still matches the current mirror version, the initial
// IsAccessSummaryMirrorCurrent certification is skipped. Mid/tail mirror,
// registry and invalidation rechecks always apply; a proof mismatch simply
// falls back to full certification.
[[nodiscard]] bool TryRefreshTableUmaBuffersFromSummary(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    const TableResourceAccessSummary* summary,
    UINT refreshCount,
    UINT* outSyncedCount,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    const pc_compat::ScarlettDescriptorBridge::MirrorMetadataVersion* initialMirrorProof,
    UINT relativeSlotStart = 0u) noexcept;

// Shared basic UAV view parsing (element size, byte range, native-width
// fetch on demand). Defined in uma_buffer_refresh_state.cpp; consumed by the
// alias scan and deferred-write recording paths.
void ParseNativeUavViewBasic(
    ID3D12Resource* resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& view,
    bool needNativeWidth,
    bool& outIsBufferView,
    bool& outFetchedResourceDesc,
    D3D12_RESOURCE_DESC& outResourceDesc,
    UINT64& outElemBytes,
    UINT64& outBeginBytes,
    UINT64& outRawSpanBytes,
    bool& outRangeValid) noexcept;

// Scans up to min(tableCount, 512) (or 256 when tableCount > 1024) CpuMirrorToken entries starting at titleHandle, refreshes
// every D3D12_SRV_DIMENSION_BUFFER SRV/LazySrv slot via ComputeBufferSrvByteRange + RefreshUmaBufferRange, and returns the
// number of buffer views that performed an upload/copy. A supplied token span
// is a snapshot of the contiguous prefix starting at titleHandle.
UINT RefreshTranslatedTableUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    UINT64 titleHandle,
    UINT tableCount,
    std::span<const ScarlettDescriptorBridge::CpuMirrorToken> preScannedTokens = {},
    const PreScannedTableUmaHint* preScannedHint = nullptr) noexcept;

// Refreshes UMA backing memory for direct-visible BUFFER SRV views materialized in visibleHeap
// (for shaders carrying kFeatSlotStrides that index ResourceDescriptorHeap outside bound tables).
// Performs at most one full non-empty-stripe sweep per (visibleHeap, frameKey) plus incremental
// drains of direct-visible buffer SRVs newly materialized within the same frame.
UINT RefreshBindlessHeapUmaBuffers(
    const UmaBufferRefreshContext& ctx,
    const pc_compat::ScarlettDescriptorBridge* descriptors,
    ID3D12DescriptorHeap* visibleHeap,
    UINT64 frameKey) noexcept;

// Evicts per-resource tracking metadata when a native buffer is destroyed.
void ForgetUmaRefreshedBuffer(ID3D12Resource* nativeBuffer) noexcept;

// Submit-time prologue upload hub for deferred DEFAULT-heap UMA buffer copies.
[[nodiscard]] bool HasPendingUmaBufferPrologueUploads() noexcept;
[[nodiscard]] HRESULT PrepareUmaBufferPrologueUpload(
    ID3D12Device* desktopDevice,
    D3D12_COMMAND_LIST_TYPE queueType,
    UmaBufferPrologueUpload& outUpload) noexcept;
// Serialize wait/prepare/handoff across queue types. Resource teardown uses a separate lock.
[[nodiscard]] std::unique_lock<std::mutex> LockUmaBufferPrologueSubmission();
// A recording failure can retry the original snapshots; only a native handoff consumes them.
void FinishUmaBufferPrologueUpload(UmaBufferPrologueUpload& upload, bool nativeExecuted) noexcept;
// Unified submission-time UMA sync & GPU-write publication plan (P0-R1 + P0-R2):
// Built ONCE per ExecuteCommandLists batch under a single bucket lock per submitted
// list so readback-wait range collection, coalesced XMem WriteWatch draining, CPU->GPU
// upload staging, and GPU-write journal publication never re-collect, re-sort, or
// re-pin records.
struct DeferredUmaSyncRange {
    pc_compat::ReadbackPublicationRange range{};
    const ID3D12Resource* nativeBuffer = nullptr;
};

struct DeferredGpuWriteRange {
    ID3D12Resource* resource = nullptr;
    UINT64 begin = 0ull;
    UINT64 end = 0ull;
};

struct SubmissionUmaPlan {
    struct Entry {
        std::shared_ptr<uma_refresh_detail::BufferSyncRecord> record;
        ID3D12Resource* nativeBuffer = nullptr;
        UINT64 titleBaseAddr = 0ull;
        UINT64 backingBytes = 0ull;
        UINT64 begin = 0ull;
        UINT64 end = 0ull;
        bool requireGpuReadOnlyUpload = false;
        UmaBufferBinding binding;
    };

    std::vector<Entry> entries;
    std::vector<DeferredUmaSyncRange> readbackWaitRanges;
    std::vector<DeferredGpuWriteRange> gpuWrites;
    UINT64 mappingGen = 0ull;

    void Clear() noexcept
    {
        entries.clear();
        readbackWaitRanges.clear();
        gpuWrites.clear();
        mappingGen = 0ull;
    }

    [[nodiscard]] bool Empty() const noexcept
    {
        return entries.empty() && gpuWrites.empty();
    }
};

void BuildSubmissionUmaPlan(
    ID3D12Device* desktopDevice,
    std::span<const UmaSubmittedListKey> submittedLists,
    bool buildReadbackWaitRanges,
    SubmissionUmaPlan& outPlan) noexcept;
void ExecuteSubmissionUmaPlan(
    ID3D12Device* desktopDevice,
    const SubmissionUmaPlan& plan,
    bool waitedForReadbacks = false) noexcept;
void PublishSubmissionGpuWrites(const SubmissionUmaPlan& plan) noexcept;

// Deferred per-command-list GPU buffer write publication (runs at submission time
// immediately AFTER ExecuteSubmissionUmaPlan so recording-time UAV bindings
// never prematurely carve out CPU pre-dispatch zero-initialization on another batch).
void RecordListDeferredGpuWriteRange(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept;
void RecordListDeferredGpuUavWrite(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    ID3D12Resource* nativeBuffer,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc) noexcept;
void RecordListDeferredLeaseUavWrites(
    ID3D12Device* device,
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const pc_compat::ScarlettDescriptorBridge::DynamicTableLease* lease,
    UINT maxSlotCount = (std::numeric_limits<UINT>::max)()) noexcept;
void RecordDeferredOrImmediateBufferGpuWrite(
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept;
[[nodiscard]] bool HasListDeferredGpuWriteOverlap(
    const void* listKey,
    UINT64 listIdentity,
    UINT64 listGeneration,
    const ID3D12Resource* nativeBuffer,
    UINT64 offset,
    UINT64 bytes) noexcept;
// Notifies any tracked BufferSyncRecord that an already-submitted batch published
// a GPU write on nativeBuffer (immediately protecting GPU output from any
// later-submitting list's initial landing), and seeds baseline CPU sub-range hashes
// for the at most 2 unaligned 4 KiB boundary pages of a bounded GPU-written range.
void NoteSubmittedGpuWriteOnUmaBuffer(
    ID3D12Resource* nativeBuffer,
    UINT64 begin,
    UINT64 end) noexcept;
// RAII scope activating deferred buffer GPU write routing on the current recording thread.
class ScopedDeferredGpuWriteList final {
public:
    ScopedDeferredGpuWriteList(
        ID3D12Device* device,
        const void* listKey,
        UINT64 listIdentity,
        UINT64 listGeneration) noexcept;
    ~ScopedDeferredGpuWriteList() noexcept;
    ScopedDeferredGpuWriteList(const ScopedDeferredGpuWriteList&) = delete;
    ScopedDeferredGpuWriteList& operator=(const ScopedDeferredGpuWriteList&) = delete;
private:
    ID3D12Device* prevDevice_ = nullptr;
    const void* prevListKey_ = nullptr;
    UINT64 prevListIdentity_ = 0ull;
    UINT64 prevListGeneration_ = 0ull;
};
void ForgetUmaListRefs(const void* listKey) noexcept;
void NoteUmaBufferPrologueSubmitted(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue,
    ID3D12Fence* fence,
    UINT64 fenceValue,
    std::span<ID3D12Resource* const> destinations = {}) noexcept;
[[nodiscard]] HRESULT WaitForCrossQueueUmaBufferUploads(
    ID3D12Device* desktopDevice,
    ID3D12CommandQueue* submitQueue,
    const pc_compat::uma_upload::ConsumerResourceWaitFilter* filter = nullptr) noexcept;
void ForgetUmaBufferPrologueQueue(ID3D12CommandQueue* queue) noexcept;
void ForgetUmaBufferPrologueDevice(ID3D12Device* device) noexcept;

// Returns true when nativeBuffer is already known to never require DEFAULT-heap CPU->GPU
// UMA sync (e.g., in-place zero-copy heap or READBACK heap), so bindless descriptor tracking
// can avoid enqueueing and sweeping it.
[[nodiscard]] bool IsUmaBufferKnownSkipForBindless(const ID3D12Resource* nativeBuffer) noexcept;

// Push notification from DirectStorage (XCRDAPI) when DMA/file decompression writes
// into [titleOrCpuVa, titleOrCpuVa + sizeBytes). Marks canonical 64 KiB streaming pages
// dirty (required for GpuOnly pages where bit63=1, bit62=0) and disarms any armed
// PAGE_READONLY guards covering that range.
void MarkDirectStorageDirtyRange(UINT64 titleOrCpuVa, UINT64 sizeBytes) noexcept;

// For WriteWatch-backed buffers, drains kernel MEM_WRITE_WATCH dirty bits into
// UmaPageEpochRadix BEFORE a GPU-to-CPU readback writes into title RAM so genuine prior
// CPU writes remain visible while the readback's own writes are cleanly drained after.
// Returns true iff sourceNative is tracked in a WriteWatch domain.
[[nodiscard]] bool PreDrainXmemWriteWatchForReadback(
    ID3D12Resource* sourceNative,
    UINT64 dstStartVa,
    UINT64 dstBytes) noexcept;

// Marks the exact changed byte range landed by a GPU-to-CPU placed-buffer readback
// dirty for overlapping sibling placed buffers while keeping sourceNative itself from
// re-uploading its own readback bytes over newer GPU output or falsely clearing its
// GpuWrittenResourceTracker ownership.
void NoteGpuReadbackLandedIntoTitleRange(
    ID3D12Resource* sourceNative,
    UINT64 changedStartVa,
    UINT64 changedBytes) noexcept;

// Ensures XCRDAPI.dll write-completion notifications are dynamically hooked (callback or drain
// fallback) and forwarded into MarkDirectStorageDirtyRange. Safe to call repeatedly; fast no-op
// once connected.
void EnsureDirectStorageWriteNotifyHooked() noexcept;

// Invalidates cached streaming-pool page classifications, RO-guard state, and per-list refresh
// memos when Pool A/B physical mappings change. Pass ranges=nullptr with count>0 for bulk reset.
void InvalidateUmaBufferPoolRanges(
    const std::pair<UINT64, UINT64>* ranges,
    size_t count) noexcept;

// Telemetry and diagnostics.
void NoteReadbackCompletionProfileTicks(
    UINT64 publishTicks,
    UINT64 notifyTicks,
    UINT64 writes32Ticks) noexcept;
[[nodiscard]] UmaBufferRefreshStats SnapshotUmaBufferRefreshStats() noexcept;
[[nodiscard]] bool FormatUmaBufferRefreshTelemetry(char* outBuf, size_t outBufBytes) noexcept;
[[nodiscard]] bool FormatUmaBufferRefreshProfTelemetry(char* outBuf, size_t outBufBytes, double msPerTick) noexcept;

} // namespace pc_compat::d3d12_internal
