#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stddef.h>

/* Public C-ABI declarations for xmem.dll mapping observations and transfers.
 * Downstream callers (e.g. d3d12_xs) may include this header from C or C++,
 * or resolve XMemCompatQueryRegionMetadata via GetProcAddress(hXmem, ...). */

#ifdef __cplusplus
extern "C" {
#endif

#define XMEM_COMPAT_MEMORY_TYPE_NONE 0xFFu

typedef enum XMemCompatMappingCategory {
    XMEM_COMPAT_MAPPING_UNKNOWN = 0,
    XMEM_COMPAT_MAPPING_PRIVATE_VIRTUAL = 1,
    XMEM_COMPAT_MAPPING_XMEM_ALLOC_HEAP = 2,
    XMEM_COMPAT_MAPPING_XMEM_ALLOC_VIRTUAL = 3,
    XMEM_COMPAT_MAPPING_EXTERNAL_PLACEHOLDER_DIRECT = 4,
    XMEM_COMPAT_MAPPING_MANAGED_POOL_DIRECT = 5,
    XMEM_COMPAT_MAPPING_MANAGED_POOL_ALIAS = 6,
    XMEM_COMPAT_MAPPING_PLACEHOLDER_UNMAPPED = 7,
    XMEM_COMPAT_MAPPING_PRIVATE_RESERVED = 8
} XMemCompatMappingCategory;

#define XMEM_COMPAT_REGION_FLAG_HAS_WRITE_WATCH 0x0001u
#define XMEM_COMPAT_REGION_FLAG_ADDRESS_32BIT   0x0002u
#define XMEM_COMPAT_REGION_FLAG_DEMAND_COMMIT   0x0004u
#define XMEM_COMPAT_REGION_FLAG_GPU_OPTIMAL     0x0008u
#define XMEM_COMPAT_REGION_FLAG_PENDING_UNMAP   0x0010u
#define XMEM_COMPAT_REGION_FLAG_COMMITTED       0x0020u
#define XMEM_COMPAT_REGION_FLAG_HAS_LOGICAL_POOL_PEER 0x0040u

typedef struct _XMEM_COMPAT_REGION_METADATA {
    UINT32 structSize;
    UINT8 mappingCategory;
    UINT8 memoryType;
    UINT16 flags;
    DWORD originalProtect;
    DWORD originalAllocType;
    ULONGLONG xmemFlags;
    ULONGLONG physicalFlags;
    UINT64 regionBase;
    UINT64 regionSize;
} XMEM_COMPAT_REGION_METADATA;

/* Query read-only XMem/GDKX metadata for an address tracked by xmem.dll.
 * - On input, outMetadata must be non-null; outMetadata->structSize may be 0
 *   or >= sizeof(XMEM_COMPAT_REGION_METADATA).
 * - Returns TRUE when address resolves to a live tracked xmem region and fills
 *   all fields; returns FALSE (with mappingCategory = XMEM_COMPAT_MAPPING_UNKNOWN
 *   and memoryType = XMEM_COMPAT_MEMORY_TYPE_NONE) when untracked, stale, or invalid.
 * - For XMemAlloc allocations backed by the CRT aligned heap (MemoryType == 0,
 *   alignment < 64 KiB, non-32-bit), lookup matches the allocation base address.
 *   All virtual-backed XMemAlloc and XMemVirtualAlloc regions resolve both base
 *   and interior addresses. */
BOOL WINAPI XMemCompatQueryRegionMetadata(
    UINT64 address,
    XMEM_COMPAT_REGION_METADATA* outMetadata);

/* Observes the public mapping generation outside active mapping batches and
 * physical page withdrawals. Returns FALSE without waiting if either is active
 * or transitions during sampling. On failure, stores zero when outGeneration
 * is non-null. */
BOOL WINAPI XMemCompatTryGetStableMappingGeneration(UINT64* outGeneration);
UINT64 WINAPI XMemCompatGetMappingGeneration(void);

/* Physical-page transfers and virtual range lookup shared by the storage and
 * graphics bridges. Callers resolve these entry points dynamically. */
BOOL WINAPI XMemCompatQueryPhysicalPageSpan(
    const ULONG_PTR* pages, UINT16 pageOffset, SIZE_T bytes, SIZE_T* outPageCount);
BOOL WINAPI XMemCompatWritePhysicalPages(
    const ULONG_PTR* pages, SIZE_T pageCount, UINT16 pageOffset, const void* src, SIZE_T bytes);
BOOL WINAPI XMemCompatReadPhysicalPages(
    const ULONG_PTR* pages, SIZE_T pageCount, UINT16 pageOffset, void* dst, SIZE_T bytes);
typedef void (WINAPI* XMemCompatMappedRangeCallbackFn)(UINT64 virtualAddress, UINT64 bytes, void* context);
BOOL WINAPI XMemCompatEnumMappedRangesForPhysicalPages(
    const ULONG_PTR* pages, SIZE_T pageCount, UINT16 pageOffset, SIZE_T bytes,
    XMemCompatMappedRangeCallbackFn callback, void* context);
DWORD WINAPI XMemCompatQueryUmaRange(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa);
UINT64 WINAPI XMemCompatTranslateAliasAddress(UINT64 address);
int WINAPI XMemCompatQueryMappedIdentity(UINT64 titleVa, UINT64 cpuVa, SIZE_T bytes, UINT64* identity);
BOOL WINAPI XMemCompatWriteMappedChecked(
    UINT64 titleVa, UINT64 cpuVa, UINT64 identity, const void* src, SIZE_T bytes);

typedef struct XMemCompatWriteRun {
    UINT64 offsetInPage;
    const void* src;
    SIZE_T bytes;
} XMemCompatWriteRun;

/* Validates the mapping identity and every run before publishing the writes. */
BOOL WINAPI XMemCompatWriteMappedCheckedRuns(
    UINT64 pageTitleVa, UINT64 pageCpuVa, UINT64 pageIdentity, SIZE_T pageSpanBytes,
    const XMemCompatWriteRun* runs, SIZE_T runCount);
BOOL WINAPI XMemCompatCommitMappedRange(UINT64 cpuVa, SIZE_T bytes);

typedef struct XMemCompatPageIdentityEntry {
    UINT64 cpuVa;
    UINT64 physicalPfn; /* zero for ordinary non-pool memory */
} XMemCompatPageIdentityEntry;

/* Observes all pages in a title range at one mapping generation. */
BOOL WINAPI XMemCompatQueryMappedIdentityRange(
    UINT64 startTitleVa, SIZE_T totalBytes, XMemCompatPageIdentityEntry* outPages,
    UINT32 maxPages, UINT32* outPageCount, UINT64* outMappingGen);

typedef struct XMemCompatSectionRangeEpoch {
    UINT32 sectionSlotId;
    UINT32 firstChunk;
    UINT32 chunkCount;
    UINT32 reserved;
    UINT64 expectedEpochSum;
    UINT64 mappingGen;
} XMemCompatSectionRangeEpoch;

/* Captures 4 MiB chunk epochs for a contiguous range in one section.
 * Revalidation is lock-free and treats a retired slot as stale. */
BOOL WINAPI XMemCompatQuerySectionRangeEpoch(
    UINT64 startTitleVa, SIZE_T totalBytes, XMemCompatSectionRangeEpoch* outEpoch);
BOOL WINAPI XMemCompatIsSectionRangeUnchanged(const XMemCompatSectionRangeEpoch* token);

typedef struct XMemCompatPageGuardBatchEntryV2 {
    UINT64 physicalId;
    UINT64 sectionMapEpoch;
    UINT64 peerPageVa64k;
    UINT32 writableAliasCount;
    UINT32 failReason;
} XMemCompatPageGuardBatchEntryV2;

/* Batch queries report one peer when exactly two aliases exist. Use the
 * single-page query for the complete alias set when arming a page. */
BOOL WINAPI XMemCompatQueryPageGuardInfoBatchV2(
    UINT64 startPageVa64k, UINT32 maxPages, XMemCompatPageGuardBatchEntryV2* outEntries,
    UINT32* outCount, UINT64* outMappingGeneration);
BOOL WINAPI XMemCompatQueryPageGuardInfoEx(
    UINT64 pageVa64k, UINT64* outPhysicalId, UINT64* outAliasPages64k,
    UINT32 maxAliasPages, UINT32* outWritableAliasCount, UINT64* outSectionMapEpoch,
    UINT64* outMappingGeneration, UINT32* outFailReason);

/* Lock-free generation covering logical placeholder-pool aliases for `address`.
 * Increments when placeholder-pool topology changes, when a non-fast pool
 * mutates, or when any same-size PEER placeholder pool of `address`'s pool
 * maps, unmaps, or completes a deferred unmap. Mappings/unmaps strictly inside
 * `address`'s own pool do NOT bump this generation (they bump that range's
 * XMemCompatSectionRangeEpoch). Returns 0 when an active batch or concurrent
 * topology transition prevents a stable sample; callers must treat 0 as uncached. */
UINT64 WINAPI XMemCompatGetLogicalPoolPeerGeneration(UINT64 address);

/* One live physical alias interval. sourceOffset is relative to startTitleVa.
 * Each byte in the interval has the same physical identity at both addresses. */
typedef struct XMemCompatPhysicalAliasSpan {
    UINT64 sourceOffset;
    UINT64 aliasVa;
    UINT64 bytes;
} XMemCompatPhysicalAliasSpan;

/* Returns other virtual addresses for the tracked physical bytes in the source
 * range, including existing XMem pool aliases. An ordinary or unmapped range
 * may return an empty result. Capacity can be queried with a null array and zero
 * maxSpans. When capacity is insufficient, FALSE reports the required size and
 * observed generation without modifying outSpans. Other failures report zero
 * requiredCount and generation. Revalidate the generation before using results. */
BOOL WINAPI XMemCompatQueryPhysicalAliases(
    UINT64 startTitleVa,
    SIZE_T totalBytes,
    XMemCompatPhysicalAliasSpan* outSpans,
    UINT32 maxSpans,
    UINT32* requiredCount,
    UINT64* outMappingGen);

typedef struct XMemCompatPhysicalAliasQuery {
    UINT64 startTitleVa;
    SIZE_T totalBytes;
} XMemCompatPhysicalAliasQuery;

typedef struct XMemCompatPhysicalAliasSlice {
    UINT32 firstSpan;
    UINT32 spanCount;
} XMemCompatPhysicalAliasSlice;

/* Captures all queries under the same XMem read locks. Each output slice
 * indexes outSpans and uses offsets relative to its own source range.
 * outSlices must have queryCount entries. Insufficient capacity reports
 * count and generation without writing either array. Any other failure
 * leaves both arrays unchanged and reports zero count and generation. */
BOOL WINAPI XMemCompatQueryPhysicalAliasesBatch(
    const XMemCompatPhysicalAliasQuery* queries,
    UINT32 queryCount,
    XMemCompatPhysicalAliasSpan* outSpans,
    UINT32 maxSpans,
    XMemCompatPhysicalAliasSlice* outSlices,
    UINT32* requiredCount,
    UINT64* outMappingGen);

#define XMEM_COMPAT_PHYSICAL_LAYOUT_CPU_COMMITTED 0x01u

/* One ordered interval in a title window. A live interval identifies its first
 * 4 KiB PFN and its offset in the backing section. cpuVa carries the resolved
 * byte offset in the first page and may differ from the requested title VA.
 * The CPU commitment flag samples section commitment independently of PFN
 * liveness. An interval with firstPfn == 0 has no certified physical identity. */
typedef struct XMemCompatPhysicalLayoutSpan {
    UINT64 sourceOffset;
    UINT64 bytes;
    UINT64 cpuVa;
    UINT64 firstPfn;
    UINT64 sectionOffset;
    UINT32 sectionSlotId;
    UINT32 flags;
} XMemCompatPhysicalLayoutSpan;

/* All windows are inspected under one stable mapping generation. Each slice
 * covers its entire requested window, including intervals without a live PFN.
 * This observation does not pin the mapping or keep the PFNs alive.
 * Insufficient capacity reports count and generation without modifying either
 * array. Other failures leave the arrays unchanged and report zero outputs. */
BOOL WINAPI XMemCompatQueryPhysicalLayoutBatch(
    const XMemCompatPhysicalAliasQuery* queries,
    UINT32 queryCount,
    XMemCompatPhysicalLayoutSpan* outSpans,
    UINT32 maxSpans,
    XMemCompatPhysicalAliasSlice* outSlices,
    UINT32* requiredCount,
    UINT64* outMappingGen);

typedef struct XMemCompatPhysicalLayoutLease XMemCompatPhysicalLayoutLease;
typedef HRESULT (WINAPI* XMemCompatPhysicalLayoutOperation)(void* context);

/* Captures complete, directly mapped, committed physical windows from the
 * generation returned by XMemCompatQueryPhysicalLayoutBatch. The lease keeps
 * the original backing sections alive. Mapping operations can still retire
 * the virtual views and their PFNs. ERROR_RETRY means the snapshot changed or
 * a window is no longer eligible. ERROR_BUSY means a mapping writer is active.
 * On failure outLease is cleared. */
HRESULT WINAPI XMemCompatAcquireDirectPhysicalLayoutLease(
    const XMemCompatPhysicalAliasQuery* queries, UINT32 queryCount, UINT64 expectedMappingGen,
    XMemCompatPhysicalLayoutLease** outLease);

/* Revalidates all leases and calls operation with remap and PFN free excluded.
 * Only the actual enqueue belongs in operation. Do not wait, reenter XMem, or
 * acquire locks needed by XMem callers while the operation runs. On ERROR_BUSY
 * retry outside submission locks. On ERROR_RETRY at least one observed view or
 * physical page has retired. Both return without calling operation. The result
 * of a called operation is returned unchanged. Preserve the lease through GPU
 * completion when the submitted work uses its sections. */
HRESULT WINAPI XMemCompatWithPhysicalLayoutLeases(
    const XMemCompatPhysicalLayoutLease* const* leases, UINT32 leaseCount,
    XMemCompatPhysicalLayoutOperation operation, void* context);

/* Maps the next contiguous section run of a leased window into an independent
 * OS view. The caller owns the view (UnmapViewOfFile), imports at view + offset,
 * advances by outBytes, and still validates the title lease before enqueue. */
HRESULT WINAPI XMemCompatOpenLeasedPhysicalView(
    const XMemCompatPhysicalLayoutLease* lease, UINT32 windowIndex, SIZE_T windowOffset,
    void** outView, SIZE_T* outOffset, SIZE_T* outBytes);

typedef struct XMemCompatLeasedPhysicalWriteRun {
    SIZE_T offsetInRange;
    const void* src;
    SIZE_T bytes;
} XMemCompatLeasedPhysicalWriteRun;

/* Publishes changed GPU bytes to a captured window's original physical
 * allocation, including across a title VA remap. Runs are sorted by offset
 * and disjoint within the specified subrange. The sources must stay readable.
 * A retired destination PFN rejects the whole set before any store. Call
 * from fence completion, outside queue and XMem admission locks. */
HRESULT WINAPI XMemCompatWriteLeasedPhysicalRangeRuns(
    const XMemCompatPhysicalLayoutLease* lease, UINT64 windowTitleVa,
    SIZE_T windowOffset, SIZE_T spanBytes, const XMemCompatLeasedPhysicalWriteRun* runs, SIZE_T runCount);

void WINAPI XMemCompatReleasePhysicalLayoutLease(XMemCompatPhysicalLayoutLease* lease);

/* Non-blocking accounting snapshot. Logical title allocation sizes and
 * live XMem-owned section commitment are different, overlapping views.
 * Section bytes are counted once per SectionBlock, not per mapped alias.
 * Exported/imported OS section leases outside XMem ownership are excluded.
 * Fields are atomic samples, not one globally synchronized transaction. */
typedef struct _XMEM_COMPAT_MEMORY_ACCOUNTING {
    UINT32 structSize;
    UINT32 reserved;
    UINT64 conventionalBytes;
    UINT64 physicalBytes;
    UINT64 virtualBytes;
    UINT64 gpuOptimalBytes;
    UINT64 sectionCount;
    UINT64 sectionBytes;
    UINT64 sectionCommittedBytes;
    UINT64 demandSectionBytes;
    UINT64 demandCommittedBytes;
} XMEM_COMPAT_MEMORY_ACCOUNTING;

BOOL WINAPI XMemCompatQueryMemoryAccounting(XMEM_COMPAT_MEMORY_ACCOUNTING* outAccounting);

#ifdef __cplusplus
} /* extern "C" */
#endif

typedef BOOL(WINAPI* PfnXMemCompatQueryRegionMetadata)(
    UINT64 address,
    XMEM_COMPAT_REGION_METADATA* outMetadata);
typedef UINT64(WINAPI* PfnXMemCompatGetLogicalPoolPeerGeneration)(
    UINT64 address);

#ifdef __cplusplus
static_assert(sizeof(XMEM_COMPAT_REGION_METADATA) == 48u,
              "XMEM_COMPAT_REGION_METADATA must remain a packed 48-byte C-ABI struct");
static_assert(sizeof(XMemCompatPhysicalLayoutSpan) == 48u,
              "XMemCompatPhysicalLayoutSpan must remain a 48-byte C-ABI struct");
static_assert(sizeof(XMemCompatPageGuardBatchEntryV2) == 32u);
static_assert(sizeof(XMemCompatWriteRun) == 3u * sizeof(UINT64) &&
              offsetof(XMemCompatWriteRun, src) == 8u &&
              offsetof(XMemCompatWriteRun, bytes) == 16u);
static_assert(sizeof(XMemCompatPageIdentityEntry) == 16u &&
              offsetof(XMemCompatPageIdentityEntry, physicalPfn) == 8u);
static_assert(sizeof(XMemCompatSectionRangeEpoch) == 32u &&
              offsetof(XMemCompatSectionRangeEpoch, expectedEpochSum) == 16u &&
              offsetof(XMemCompatSectionRangeEpoch, mappingGen) == 24u);
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(XMEM_COMPAT_REGION_METADATA) == 48u,
               "XMEM_COMPAT_REGION_METADATA must remain a packed 48-byte C-ABI struct");
_Static_assert(sizeof(XMemCompatPhysicalLayoutSpan) == 48u,
               "XMemCompatPhysicalLayoutSpan must remain a 48-byte C-ABI struct");
_Static_assert(sizeof(XMemCompatWriteRun) == 24u &&
               offsetof(XMemCompatWriteRun, src) == 8u &&
               offsetof(XMemCompatWriteRun, bytes) == 16u,
               "XMemCompatWriteRun ABI");
_Static_assert(sizeof(XMemCompatPageIdentityEntry) == 16u &&
               offsetof(XMemCompatPageIdentityEntry, physicalPfn) == 8u,
               "XMemCompatPageIdentityEntry ABI");
_Static_assert(sizeof(XMemCompatSectionRangeEpoch) == 32u &&
               offsetof(XMemCompatSectionRangeEpoch, expectedEpochSum) == 16u &&
               offsetof(XMemCompatSectionRangeEpoch, mappingGen) == 24u,
               "XMemCompatSectionRangeEpoch ABI");
#endif
