#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000005
#endif

#include <windows.h>
#include <psapi.h>

#include "../common/srw_lock.h"
#include "../debug_trace.h"
#include "../page_audit_ring.h"
#include "xmem_write_watch.h"
#include "xmem_defer_unmap.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

extern "C" pc_compat::XMemAuditRing g_xmemPageAuditRing;

namespace pc_compat::xmem {

// Standard page and alignment granularities.
inline constexpr SIZE_T kPage4KiB = 4u * 1024u;
inline constexpr SIZE_T kPage64KiB = 64u * 1024u;
inline constexpr SIZE_T kPage2MiB = 2u * 1024u * 1024u;
inline constexpr SIZE_T kPage4MiB = 4u * 1024u * 1024u;
inline constexpr UINT64 kMiB = 1024ull * 1024ull;
inline constexpr UINT64 kGiB = 1024ull * 1024ull * 1024ull;
inline constexpr UINT64 kXMemMinGameBudgetMiB = 4096ull;
inline constexpr UINT64 kXMemMaxGameBudgetMiB = 32768ull;
inline constexpr UINT64 kXMemXssGameLimitMiB = 8192ull;
inline constexpr UINT64 kXMemXsxGameLimitMiB = 13824ull;
inline constexpr UINT64 kXMemXsxGpuOptLimitMiB = 10240ull;
inline constexpr UINT64 kXMemMinGpuOptBudgetMiB = 3584ull;
inline constexpr SIZE_T kMinAllocAlignment = 64u;
inline constexpr SIZE_T kMaxAllocAlignment = kPage4MiB;
inline constexpr SIZE_T kMaxCoalescedViewBytes = 64u * 1024u * 1024u;
inline constexpr SIZE_T kDemandCommitSectionThresholdBytes = 256u * 1024u * 1024u;
inline constexpr SIZE_T kDemandCommitBulkMapThresholdBytes = 128u * 1024u * 1024u;
inline constexpr SIZE_T kDemandCommitVehChunkBytes = 2u * 1024u * 1024u;
inline constexpr uintptr_t kXbox40BitMaxEnd = 0x000000FFFFFFFFFFull;
inline constexpr UINT64 kNoMappingTrace = (std::numeric_limits<UINT64>::max)();

// Official GDKX (xbox/include/xmem.h) virtual allocation & page-size flags.
// Note: MEM_2MB_PAGES (0x20000000) shares the Win32 MEM_LARGE_PAGES bit, and
// MEM_64K_PAGES (0x20400000) is (MEM_2MB_PAGES | MEM_PHYSICAL).
// Always test kXboxMem64kPages before kXboxMem2MbPages.
inline constexpr DWORD kXboxMemTitleOverride = 0x04000000u;
inline constexpr DWORD kXboxMemTitleOverrideAlt = 0x08000000u;
inline constexpr DWORD kXboxMemGraphics = 0x10000000u;
inline constexpr DWORD kXboxMem2MbPages = 0x20000000u;                     // MEM_2MB_PAGES / XMEM_2MB_CLUSTERS
inline constexpr DWORD kXboxMem64kPages = kXboxMem2MbPages | MEM_PHYSICAL; // 0x20400000 (MEM_64K_PAGES)
inline constexpr DWORD kXboxMem4MbPages = MEM_4MB_PAGES;                   // 0x80000000 (legacy ERA 4 MiB)

static_assert(kXboxMem2MbPages == 0x20000000u, "MEM_2MB_PAGES must equal 0x20000000");
static_assert(kXboxMem64kPages == 0x20400000u, "MEM_64K_PAGES must equal 0x20400000");
static_assert(kXboxMem64kPages == (kXboxMem2MbPages | MEM_PHYSICAL), "MEM_64K_PAGES must be MEM_2MB_PAGES | MEM_PHYSICAL");
static_assert(kXboxMem4MbPages == 0x80000000u, "MEM_4MB_PAGES must equal 0x80000000");

// Official GDKX XMemFlags low-32-bit constants.
inline constexpr DWORD kXboxXMemCpu = 0x00000001u;
inline constexpr DWORD kXboxXMemGraphics = 0x00000003u;
inline constexpr DWORD kXboxXMemGraphics32Bit = 0x00000007u;
inline constexpr DWORD kXboxXMemTool = 0x00000010u;
inline constexpr DWORD kXboxXMemMappable = 0x00000020u;
inline constexpr DWORD kXboxXMem2MbAlign = 0x00000040u;
inline constexpr DWORD kXboxXMemStdBwReq = 0x00000080u;
inline constexpr DWORD kXboxXMemStdBwPref = 0x00000180u;
inline constexpr DWORD kXboxXMemGpuOptBwReq = 0x00000280u;
inline constexpr DWORD kXboxXMemGpuOptBwPref = 0x00000380u;

inline constexpr DWORD kXboxPageGraphicsNoAccess = PAGE_GRAPHICS_NOACCESS;                 // 0x00000800
inline constexpr DWORD kXboxPageGraphicsReadOnly = PAGE_GRAPHICS_READONLY;                 // 0x00001000 (PAGE_GPU_READONLY)
inline constexpr DWORD kXboxPageGraphicsReadWrite = PAGE_GRAPHICS_READWRITE;               // 0x00002000
inline constexpr DWORD kXboxPageGraphicsExecute = PAGE_GRAPHICS_EXECUTE;                   // 0x00004000
inline constexpr DWORD kXboxPageGraphicsExecuteRead = PAGE_GRAPHICS_EXECUTE_READ;          // 0x00008000
inline constexpr DWORD kXboxPageGraphicsExecuteReadWrite = PAGE_GRAPHICS_EXECUTE_READWRITE;// 0x00010000
inline constexpr DWORD kXboxPageGraphicsCoherent = PAGE_GRAPHICS_COHERENT;                 // 0x00020000 (PAGE_GPU_COHERENT)
inline constexpr DWORD kXboxPageGraphicsNoCache = PAGE_GRAPHICS_NOCACHE;                   // 0x00040000
inline constexpr DWORD kXboxPageGraphicsMask =
    kXboxPageGraphicsNoAccess | kXboxPageGraphicsReadOnly | kXboxPageGraphicsReadWrite |
    kXboxPageGraphicsExecute | kXboxPageGraphicsExecuteRead | kXboxPageGraphicsExecuteReadWrite |
    kXboxPageGraphicsCoherent | kXboxPageGraphicsNoCache;

// GDKX XMEM_BASIC_INFORMATION, not Win32 MEMORY_BASIC_INFORMATION.
struct XMemBasicInformation {
    PVOID BaseAddress;
    PVOID AllocationBase;
    DWORD AllocationProtect;
    SIZE_T RegionSize;
    DWORD State;
    DWORD Protect;
    DWORD Type;
    ULONGLONG XMemFlags;
    DWORD TagCode;
    CHAR TagFourCC[4];
};
static_assert(sizeof(XMemBasicInformation) == 64);
static_assert(offsetof(XMemBasicInformation, XMemFlags) == 48);

// Official GDKX XMEM_WORKING_SET_* flags (xbox/include/xmem.h).
inline constexpr DWORD kXMemWorkingSetTitle = 0x20000001u;
inline constexpr DWORD kXMemWorkingSetTools = 0x20000002u;
inline constexpr DWORD kXMemWorkingSetStack = 0x20000004u;
inline constexpr DWORD kXMemWorkingSetKernelPool = 0x20000008u;
inline constexpr DWORD kXMemWorkingSetCpuPte = 0x20000010u;
inline constexpr DWORD kXMemWorkingSetAll =
    kXMemWorkingSetTitle | kXMemWorkingSetTools | kXMemWorkingSetStack |
    kXMemWorkingSetKernelPool | kXMemWorkingSetCpuPte;

// Official GDKX XMEM_WORKING_SET_STATISTICS (120 bytes / 0x78).
struct XMemWorkingSetStatistics {
    SIZE_T GameLimit;
    SIZE_T GameUsed;
    SIZE_T ToolsLimit;
    SIZE_T ToolsUsed;
    UINT32 StackUsed;
    UINT32 GameAllocatedPhysicalPageCount;
    SIZE_T GpuOptimalBandwidthLimit;
    SIZE_T GpuOptimalBandwidthUsed;
    SIZE_T ToolsGpuOptimalBandwidthLimit;
    SIZE_T ToolsGpuOptimalBandwidthUsed;
    UINT32 KernelPoolUsed;
    UINT32 KernelPoolLimit;
    UINT32 DirectStorageUsed;
    UINT32 FramePreserveBufferSize;
    SIZE_T GameUsedPeak;
    UINT32 GpuPageTableSize;
    UINT32 CpuPageTableSize;
    SIZE_T reserved1[2];
};

static_assert(sizeof(XMemWorkingSetStatistics) == 0x78u,
              "XMemWorkingSetStatistics must match GDKX 120-byte (0x78) layout");
static_assert(offsetof(XMemWorkingSetStatistics, GameLimit) == 0x00u);
static_assert(offsetof(XMemWorkingSetStatistics, GameUsed) == 0x08u);
static_assert(offsetof(XMemWorkingSetStatistics, ToolsLimit) == 0x10u);
static_assert(offsetof(XMemWorkingSetStatistics, ToolsUsed) == 0x18u);
static_assert(offsetof(XMemWorkingSetStatistics, StackUsed) == 0x20u);
static_assert(offsetof(XMemWorkingSetStatistics, GameAllocatedPhysicalPageCount) == 0x24u);
static_assert(offsetof(XMemWorkingSetStatistics, GpuOptimalBandwidthLimit) == 0x28u);
static_assert(offsetof(XMemWorkingSetStatistics, GpuOptimalBandwidthUsed) == 0x30u);
static_assert(offsetof(XMemWorkingSetStatistics, ToolsGpuOptimalBandwidthLimit) == 0x38u);
static_assert(offsetof(XMemWorkingSetStatistics, ToolsGpuOptimalBandwidthUsed) == 0x40u);
static_assert(offsetof(XMemWorkingSetStatistics, KernelPoolUsed) == 0x48u);
static_assert(offsetof(XMemWorkingSetStatistics, KernelPoolLimit) == 0x4Cu);
static_assert(offsetof(XMemWorkingSetStatistics, DirectStorageUsed) == 0x50u);
static_assert(offsetof(XMemWorkingSetStatistics, FramePreserveBufferSize) == 0x54u);
static_assert(offsetof(XMemWorkingSetStatistics, GameUsedPeak) == 0x58u);
static_assert(offsetof(XMemWorkingSetStatistics, GpuPageTableSize) == 0x60u);
static_assert(offsetof(XMemWorkingSetStatistics, CpuPageTableSize) == 0x64u);
static_assert(offsetof(XMemWorkingSetStatistics, reserved1) == 0x68u);

// Official GDKX XMEM_TRANSFER_TYPE (xbox/include/xmem.h).
enum XMemTransferType : int32_t {
    kXMemTransferTitleToSystem = 0,
    kXMemTransferToolsToSystem = 1,
    kXMemTransferToolsToTitle = 2,
};
static_assert(sizeof(XMemTransferType) == 4u, "XMEM_TRANSFER_TYPE must be 32-bit enum");

using PfnVirtualAlloc2 = PVOID(WINAPI*)(
    HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using PfnMapViewOfFile3 = PVOID(WINAPI*)(
    HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using PfnUnmapViewOfFile2 = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);
using PfnK32GetProcessMemoryInfo = BOOL(WINAPI*)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);

struct KernelMemoryApi {
    PfnVirtualAlloc2 virtualAlloc2 = nullptr;
    PfnMapViewOfFile3 mapViewOfFile3 = nullptr;
    PfnUnmapViewOfFile2 unmapViewOfFile2 = nullptr;
    PfnK32GetProcessMemoryInfo getProcessMemoryInfo = nullptr;
    SIZE_T allocationGranularity = kPage64KiB;

    bool HasPlaceholderSupport() const noexcept {
        return virtualAlloc2 != nullptr && mapViewOfFile3 != nullptr && unmapViewOfFile2 != nullptr;
    }
};

constexpr SIZE_T AlignUp(SIZE_T value, SIZE_T alignment) noexcept {
    if (alignment <= 1) {
        return value;
    }
    const SIZE_T mask = alignment - 1;
    if (value > (std::numeric_limits<SIZE_T>::max)() - mask) {
        return 0; // overflow sentinel
    }
    return (value + mask) & ~mask;
}

constexpr UINT64 AlignDown64(UINT64 value, UINT64 alignment) noexcept {
    if (alignment <= 1u) {
        return value;
    }
    return value & ~(alignment - 1u);
}

constexpr bool IsCpuReadableProtect(DWORD win32Protect) noexcept {
    const DWORD base = win32Protect & 0xFFu;
    return base == PAGE_READONLY ||
           base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

struct DecodedAllocAttributes {
    uint32_t objectType = 0;
    bool heapTracksAttributes = false;
    uint32_t pageSizeCode = 0;
    uint32_t allocatorId = 0;
    uint32_t alignCode = 0;
    uint32_t memProtectCode = 0;
    bool zeroInit = false;
    uint32_t memType = 0;
    SIZE_T alignment = kMinAllocAlignment;
    bool isPhysical = false;
};

constexpr DecodedAllocAttributes DecodeAllocAttributes(ULONGLONG raw) noexcept {
    DecodedAllocAttributes d{};
    d.objectType = static_cast<uint32_t>(raw & 0x1FFFULL);
    d.heapTracksAttributes = ((raw >> 13u) & 0x1ULL) != 0u;
    d.pageSizeCode = static_cast<uint32_t>((raw >> 14u) & 0x3ULL);
    d.allocatorId = static_cast<uint32_t>((raw >> 16u) & 0xFFULL);
    d.alignCode = static_cast<uint32_t>((raw >> 24u) & 0xFULL);
    d.memProtectCode = static_cast<uint32_t>((raw >> 28u) & 0x3ULL);
    d.zeroInit = ((raw >> 30u) & 0x1ULL) != 0u;
    d.memType = static_cast<uint32_t>((raw >> 31u) & 0xFULL);
    d.isPhysical = (d.memType != 0u);

    SIZE_T alignment = kMinAllocAlignment;
    if (d.alignCode > 0u) {
        const SIZE_T decoded = SIZE_T{2} << d.alignCode;
        alignment = std::clamp<SIZE_T>(decoded, kMinAllocAlignment, kMaxAllocAlignment);
    }

    switch (d.pageSizeCode) {
    case 1u:
        alignment = (std::max)(alignment, kPage64KiB);
        break;
    case 2u:
        alignment = (std::max)(alignment, kPage2MiB);
        break;
    case 3u:
        alignment = (std::max)(alignment, kPage4MiB);
        break;
    default:
        break;
    }

    if (d.isPhysical) {
        alignment = (std::max)(alignment, kPage4KiB);
    }

    d.alignment = std::clamp<SIZE_T>(alignment, kMinAllocAlignment, kMaxAllocAlignment);
    return d;
}

enum class AllocBackend : uint8_t {
    AlignedHeap = 0,
    VirtualAllocPage = 1,
};

struct HeapAllocRecord {
    void* rawBase = nullptr;
    SIZE_T requestedSize = 0;
    SIZE_T trackedBytes = 0;
    SIZE_T alignment = 0;
    ULONGLONG attributes = 0;
    AllocBackend backend = AllocBackend::AlignedHeap;
    bool isPhysical = false;
    bool hasWriteWatch = false;
};

struct SectionBlock {
    HANDLE handle = nullptr;
    SIZE_T totalBytes = 0;
    bool demandCommit = false;
    size_t commitBitmapWords = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> committedPages;
    std::atomic<uint64_t> committedPageCount{0};
    std::atomic<uint8_t*> persistentView{nullptr};
    std::mutex viewInitMutex;

    SectionBlock(HANDLE h, SIZE_T bytes, bool isDemandCommit = false) noexcept;
    ~SectionBlock() {
        uint8_t* view = persistentView.load(std::memory_order_relaxed);
        if (view) {
            UnmapViewOfFile(view);
            persistentView.store(nullptr, std::memory_order_relaxed);
        }
        if (handle) {
            CloseHandle(handle);
        }
    }

    SectionBlock(const SectionBlock&) = delete;
    SectionBlock& operator=(const SectionBlock&) = delete;

    bool AreSectionPagesCommitted(UINT64 sectionOffset, SIZE_T byteCount) const noexcept;
    void MarkSectionPagesCommitted(UINT64 sectionOffset, SIZE_T byteCount) noexcept;
    bool CommitViewRange(
        uintptr_t viewBase,
        SIZE_T viewSize,
        UINT64 viewSectionOffset,
        uintptr_t targetAddr,
        SIZE_T byteCount,
        DWORD commitProtect) noexcept;
    uint8_t* EnsurePersistentView() noexcept;
};

struct PhysicalPageRecord {
    ULONG_PTR pfn = 0;
    std::shared_ptr<SectionBlock> section;
    UINT64 sectionOffset = 0;
    SIZE_T pageSize = kPage64KiB;
    DWORD win32Protect = PAGE_READWRITE;
    ULONGLONG originalFlags = 0;
    const void* allocationCaller = nullptr;
};

// Lightweight non-owning physical page view (avoids per-page shared_ptr refcount churn).
struct ResolvedPhysPage {
    ULONG_PTR pfn = 0;
    SectionBlock* section = nullptr;
    UINT64 sectionOffset = 0;
    SIZE_T pageSize = kPage64KiB;
    DWORD win32Protect = PAGE_READWRITE;
    ULONGLONG originalFlags = 0;
    const void* allocationCaller = nullptr;
    uint32_t sectionPinIdx = 0;
};

struct PhysicalAllocChunk {
    ULONG_PTR firstPfn = 0;
    ULONG_PTR endPfn = 0;
    ULONG_PTR pfnStride = 0;
    ULONG_PTR pfnStrideMask = 0;
    ULONG_PTR pageCount = 0;
    ULONG_PTR liveCount = 0;
    SIZE_T pageSize = kPage64KiB;
    DWORD win32Protect = PAGE_READWRITE;
    ULONGLONG originalFlags = 0;
    uint8_t pfnStrideShift = 0;
    bool isGpuOptimal = false;
    const void* allocationCaller = nullptr;
    std::shared_ptr<SectionBlock> section;
    std::vector<uint64_t> liveBitmap;

    bool ContainsPfn(ULONG_PTR pfn) const noexcept {
        return pfn >= firstPfn && pfn < endPfn && ((pfn - firstPfn) & pfnStrideMask) == 0u;
    }

    ULONG_PTR IndexOf(ULONG_PTR pfn) const noexcept {
        return (pfn - firstPfn) >> pfnStrideShift;
    }

    bool IsLiveIndex(ULONG_PTR idx) const noexcept {
        const size_t w = static_cast<size_t>(idx >> 6u);
        return w < liveBitmap.size() && ((liveBitmap[w] >> (idx & 63u)) & 1ull) != 0ull;
    }

    void ClearLiveIndex(ULONG_PTR idx) noexcept {
        const size_t w = static_cast<size_t>(idx >> 6u);
        liveBitmap[w] &= ~(uint64_t{1} << (idx & 63u));
    }

    UINT64 SectionOffsetForIndex(ULONG_PTR idx) const noexcept {
        return static_cast<UINT64>(idx) * static_cast<UINT64>(pageSize);
    }
};

using SrwSharedLock = std::shared_lock<SrwLock>;
using SrwUniqueLock = std::unique_lock<SrwLock>;

struct PlaceholderSegment {
    SIZE_T size = 0;
    bool isMapped = false;
    ULONG_PTR pfn = 0;
    bool isPendingUnmap = false;
};

struct PlaceholderRegion {
    uintptr_t baseAddr = 0;
    SIZE_T totalSize = 0;
    SIZE_T defaultPageSize = kPage64KiB;
    bool usesPlaceholders = false;
    bool fastPoolRegistered = false;
    int8_t fastPoolSlot = -1;
    size_t mappedSegmentCount = 0;
    size_t pendingUnmapSegmentCount = 0;
    std::map<uintptr_t, PlaceholderSegment> segments;
};

struct ActiveSplitWindow {
    std::atomic<uint64_t> seq{0}; // odd = UnmapRangeLocked partial split in progress
    std::atomic<DWORD> ownerTid{0};
    uintptr_t mapStart = 0;
    uintptr_t cutStart = 0;
    uintptr_t cutEnd = 0;
    uintptr_t mapEnd = 0;
    // Bounds of the most recently completed split (written only while seq is odd,
    // before transitioning seq to even) so faults whose kernel->user VEH delivery
    // arrives right after a split finishes still retry cleanly.
    uintptr_t lastMapStart = 0;
    uintptr_t lastCutStart = 0;
    uintptr_t lastCutEnd = 0;
    uintptr_t lastMapEnd = 0;
};

struct ActiveMappingRecord {
    uintptr_t viewAddr = 0;
    SIZE_T viewSize = 0;
    SIZE_T pageSize = kPage64KiB;
    ULONG_PTR pageCount = 1;
    ULONG_PTR pfn = 0;
    uintptr_t ownerRegionBase = 0; // 0 if external placeholder or fallback
    bool placeholderBacked = false;
    bool demandViewRegistered = false;
    int8_t fastPoolSlot = -1;
    std::shared_ptr<SectionBlock> section;
    UINT64 sectionOffset = 0;
    const void* allocationCaller = nullptr;
    ULONGLONG originalFlags = 0;
    DWORD viewProtect = 0;
};

// Reverse index entry: one mapped view of a section, keyed by its section offset.
struct SectionViewRef {
    uintptr_t viewAddr = 0;
    SIZE_T viewSize = 0;
};

// Per-section reverse index (section offset -> views). Several views may alias the
// same offset (Pool A/B dual mapping), hence the multimap. maxViewSize bounds the
// backwards search when looking for views overlapping a section byte range.
struct SectionViewIndex {
    std::multimap<UINT64, SectionViewRef> byOffset;
    SIZE_T maxViewSize = 0;
};

struct VirtualRegionRecord {
    uintptr_t baseAddr = 0;
    SIZE_T regionSize = 0;
    SIZE_T committedBytes = 0;
    DWORD originalAllocType = 0;
    DWORD originalProtect = 0;
    bool isPlaceholder = false;
    bool hasWriteWatch = false;
    ULONGLONG xmemFlags = 0;
};

struct WriteWatchRegion {
    uintptr_t baseAddr = 0;
    SIZE_T regionSize = 0;
    bool fromVirtualAlloc = false;
};

inline constexpr size_t kHeapAllocShardCount = 32u;

#pragma warning(push)
#pragma warning(disable : 4324)
struct alignas(64) HeapAllocShard {
    SrwLock lock;
    std::unordered_map<void*, HeapAllocRecord> allocs;
};

struct XMemState {
    // Lock hierarchy (strictly acyclic):
    //   mappingLock -> physicalLock -> heapShards[0..31] -> writeWatchLock
    //   deferredUnmap.lock_ is a leaf lock below mappingLock (worker never takes mappingLock/physicalLock).
    mutable SrwLock mappingLock;
    mutable SrwLock physicalLock;
    mutable SrwLock writeWatchLock;

    HeapAllocShard heapShards[kHeapAllocShardCount]{};
    DeferredUnmapQueue deferredUnmap;
    std::vector<PhysicalAllocChunk> physicalChunks;
    std::map<uintptr_t, PlaceholderRegion> placeholderRegions;
    std::map<uintptr_t, ActiveMappingRecord> activeMappings;
    // Reverse index of activeMappings by backing section; maintained only through
    // RecordActiveMappingLocked / EraseActiveMappingLocked (guarded by mappingLock).
    std::unordered_map<const SectionBlock*, SectionViewIndex> sectionViews;
    std::map<uintptr_t, VirtualRegionRecord> virtualRegions;
    std::map<uintptr_t, WriteWatchRegion> writeWatchRegions;
    std::unordered_map<ULONG_PTR, uintptr_t> poolAPfnToVa;

    // Lock-free seqlock envelope covering all virtualRegions and placeholderRegions
    // so XMemVirtualQuery on untracked addresses skips mappingLock completely.
    std::atomic<uint64_t> virtualBoundsSeq{0};
    std::atomic<uint32_t> virtualBoundsNonEmpty{0};
    std::atomic<uintptr_t> virtualBoundsMin{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> virtualBoundsMax{0};
    // Envelope of placeholder pools that are NOT in the lock-free fast table, published
    // under virtualBoundsSeq. Lets QueryUmaRange skip mappingLock for addresses that no
    // slow-path pool can contain (heap, stack, fast pools).
    std::atomic<uintptr_t> nonFastPlaceholderMin{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> nonFastPlaceholderMax{0};
    std::atomic<SIZE_T> nonFastPlaceholderMinSize{(std::numeric_limits<SIZE_T>::max)()};
    std::atomic<SIZE_T> nonFastPlaceholderMaxSize{0};

    // Lock-free seqlock envelope covering writeWatchRegions so non-watched addresses
    // (physical pools, CRT heap, stack, untracked buffers) return FALSE with zero locks/syscalls.
    std::atomic<uint64_t> writeWatchBoundsSeq{0};
    std::atomic<uint32_t> writeWatchRegionCount{0};
    std::atomic<uintptr_t> writeWatchBoundsMin{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> writeWatchBoundsMax{0};

    std::atomic<ULONG_PTR> nextPfn{0x10000u};

    std::atomic<UINT64> activeMappedPages{0};
    std::atomic<UINT64> liveHeapAllocCount{0};
    std::atomic<UINT64> physicalLivePageCount{0};
    std::atomic<UINT64> conventionalCurrentBytes{0};
    std::atomic<UINT64> physicalCurrentBytes{0};
    std::atomic<UINT64> virtualCurrentBytes{0};
    std::atomic<UINT64> totalPeakBytes{0};
    std::atomic<UINT64> gpuOptimalCurrentBytes{0};
    std::atomic<UINT64> toolsUsedBytes{0};
    std::atomic<UINT64> toolsGpuOptimalBandwidthUsedBytes{0};

    // Working-set quotas (guarded by mappingLock).
    UINT64 gameLimitBytes = 13824ull * 1024ull * 1024ull; // XSX default: 13.5 GiB
    UINT64 toolsLimitBytes = 0ull;                        // Retail mode: no tools bank
    UINT64 gpuOptimalBandwidthLimitBytes = 10ull * 1024ull * 1024ull * 1024ull; // XSX: 10 GiB
    UINT64 toolsGpuOptimalBandwidthLimitBytes = 0ull;
    UINT32 kernelPoolLimitBytes = 64u * 1024u * 1024u;
    UINT64 detectedDiscreteVramBytes = 0ull;
    std::atomic<UINT64> configuredGameLimitBytes{13824ull * 1024ull * 1024ull};
    std::atomic<UINT64> configuredGpuOptLimitBytes{10ull * 1024ull * 1024ull * 1024ull};
    std::atomic<UINT64> budgetSoftExceedCount{0ull};

    void InitWorkingSetQuotas() noexcept;

    static size_t HeapShardIndex(const void* ptr) noexcept {
        const uint64_t h = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)) >> 6u) * 0x9E3779B97F4A7C15ull;
        return static_cast<size_t>(h >> 59u);
    }

    static void UpdatePeakAtomic(std::atomic<UINT64>& peak, UINT64 value) noexcept {
        UINT64 cur = peak.load(std::memory_order_relaxed);
        while (value > cur &&
               !peak.compare_exchange_weak(cur, value, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    void UpdateTotalPeakAtomic() noexcept {
        const UINT64 totalNow =
            conventionalCurrentBytes.load(std::memory_order_relaxed) +
            physicalCurrentBytes.load(std::memory_order_relaxed) +
            virtualCurrentBytes.load(std::memory_order_relaxed);
        UpdatePeakAtomic(totalPeakBytes, totalNow);
    }

    void AddConventionalBytes(UINT64 delta) noexcept {
        conventionalCurrentBytes.fetch_add(delta, std::memory_order_relaxed);
        UpdateTotalPeakAtomic();
    }

    void SubConventionalBytes(UINT64 delta) noexcept {
        UINT64 cur = conventionalCurrentBytes.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur >= delta) ? (cur - delta) : 0u;
            if (conventionalCurrentBytes.compare_exchange_weak(cur, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void AddPhysicalBytes(UINT64 delta) noexcept {
        physicalCurrentBytes.fetch_add(delta, std::memory_order_relaxed);
        UpdateTotalPeakAtomic();
    }

    void SubPhysicalBytes(UINT64 delta) noexcept {
        UINT64 cur = physicalCurrentBytes.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur >= delta) ? (cur - delta) : 0u;
            if (physicalCurrentBytes.compare_exchange_weak(cur, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void AddVirtualBytes(UINT64 delta) noexcept {
        virtualCurrentBytes.fetch_add(delta, std::memory_order_relaxed);
        UpdateTotalPeakAtomic();
    }

    void SubVirtualBytes(UINT64 delta) noexcept {
        UINT64 cur = virtualCurrentBytes.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur >= delta) ? (cur - delta) : 0u;
            if (virtualCurrentBytes.compare_exchange_weak(cur, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void AddGpuOptimalBytes(UINT64 delta) noexcept {
        gpuOptimalCurrentBytes.fetch_add(delta, std::memory_order_relaxed);
    }

    void SubGpuOptimalBytes(UINT64 delta) noexcept {
        UINT64 cur = gpuOptimalCurrentBytes.load(std::memory_order_relaxed);
        for (;;) {
            const UINT64 next = (cur >= delta) ? (cur - delta) : 0u;
            if (gpuOptimalCurrentBytes.compare_exchange_weak(cur, next, std::memory_order_relaxed, std::memory_order_relaxed)) {
                return;
            }
        }
    }

    void Shutdown();
};
#pragma warning(pop)

struct MapRequest {
    const char* api = "";
    const void* caller = nullptr;
    const ULONG_PTR* pfns = nullptr;
    ULONG_PTR count = 0;
    ULONG_PTR index = 0;
    ULONG_PTR pfn = 0;
    ULONG_PTR runPages = 1;
    ULONG_PTR mappedPages = 0;
    ULONG_PTR mappedViews = 0;
};

// Restore the captured error after the caller's vectors and lock are destroyed.
struct FailureLastError {
    DWORD error = ERROR_SUCCESS;
    bool failed = false;

    BOOL Return(DWORD value) noexcept {
        error = value;
        failed = true;
        return FALSE;
    }

    ~FailureLastError() {
        if (failed) SetLastError(error);
    }
};

struct MapFailure {
    const char* operation = "none";
    DWORD error = ERROR_SUCCESS;
};

struct MemoryStatusSnapshot {
    BOOL perfKnown = FALSE;
    UINT64 commitTotalBytes = 0;
    UINT64 commitLimitBytes = 0;
    UINT64 kernelNonpagedBytes = 0;
    BOOL procKnown = FALSE;
    UINT64 procPrivateBytes = 0;
    UINT64 procWorkingSetBytes = 0;
    BOOL sysKnown = FALSE;
    UINT64 availPhysBytes = 0;
    UINT64 totalPhysBytes = 0;
    UINT64 availPageFileBytes = 0;
    UINT64 totalPageFileBytes = 0;
    UINT64 availVirtualBytes = 0;
};

enum class ExternalPrepResult : uint8_t {
    Ready = 0,
    FallbackToMapViewEx = 1,
    Failed = 2,
};

struct ExternalPlaceholderSplitInfo {
    uintptr_t origStart = 0;
    SIZE_T origSize = 0;
    bool splitPerformed = false;
};

// --- xmem_audit.cpp ---
extern std::atomic<bool> g_xmemTraceEnabled;
extern std::atomic<bool> g_xmemAuditEnabled;
extern std::atomic<bool> g_xmemWriteWatchEnabled;
extern std::atomic<bool> g_xmemDeferUnmapEnabled;
extern std::atomic<SIZE_T> g_xmemDeferUnmapMaxBytes;

void InitXMemDiagFlags() noexcept;

inline bool IsXMemTraceEnabled() noexcept {
    return g_xmemTraceEnabled.load(std::memory_order_relaxed);
}

inline bool IsXMemAuditEnabled() noexcept {
    return g_xmemAuditEnabled.load(std::memory_order_relaxed);
}

inline bool IsXMemWriteWatchEnabled() noexcept {
    return g_xmemWriteWatchEnabled.load(std::memory_order_relaxed);
}

inline bool IsXMemDeferUnmapEnabled() noexcept {
    return g_xmemDeferUnmapEnabled.load(std::memory_order_relaxed);
}

inline SIZE_T XMemDeferUnmapMaxBytes() noexcept {
    return g_xmemDeferUnmapMaxBytes.load(std::memory_order_relaxed);
}

uint64_t CaptureMainExeCallerRvas() noexcept;
uint64_t CurrentAuditCallerRvas() noexcept;
uint64_t SwapAuditCallerRvas(uint64_t next) noexcept;

struct ScopedAuditCallerRvas {
    uint64_t prev = 0ull;
    bool active = false;
    ScopedAuditCallerRvas() noexcept {
        if (IsXMemAuditEnabled()) {
            prev = SwapAuditCallerRvas(CaptureMainExeCallerRvas());
            active = true;
        }
    }
    ~ScopedAuditCallerRvas() noexcept {
        if (active) {
            SwapAuditCallerRvas(prev);
        }
    }
};

void RecordXMemAudit(
    uint32_t op,
    uint64_t va,
    uint64_t pfn,
    uint64_t extra,
    uint32_t aux1,
    uint32_t aux2) noexcept;
bool IsInPoolA(uintptr_t va) noexcept;
void EnsureTitleHooksLoadedOutsideDllMain() noexcept;

// --- xmem_state.cpp ---
extern ActiveSplitWindow g_activeSplit;
extern std::atomic<uint64_t> g_xmemMappingGen;

// Bounded by the 32-bit active/peer masks. Titles reserve more than 16 placeholder
// pools; overflowing pools force every alias query onto the mappingLock slow path.
inline constexpr size_t kMaxFastPlaceholderPools = 32u;
static_assert(kMaxFastPlaceholderPools <= 32u, "fast-pool masks are uint32_t");
static_assert((kMaxFastPlaceholderPools & (kMaxFastPlaceholderPools - 1u)) == 0u,
              "fast-pool MRU indexing requires a power-of-two table");

void BumpMappingGeneration() noexcept;
int8_t RegisterFastPlaceholderPoolLocked(
    XMemState& state,
    uintptr_t baseAddr,
    SIZE_T totalSize) noexcept;
void UnregisterFastPlaceholderPoolLocked(uintptr_t baseAddr) noexcept;
void NoteNonFastPlaceholderPoolAddedLocked() noexcept;
void NoteNonFastPlaceholderPoolRemovedLocked() noexcept;
void SetFastPoolMappedBitsLocked(
    uintptr_t ownerRegionBase,
    uintptr_t viewAddr,
    SIZE_T viewSize,
    int8_t slotHint = -1) noexcept;
void ClearFastPoolMappedBitsLocked(
    uintptr_t ownerRegionBase,
    uintptr_t viewAddr,
    SIZE_T viewSize,
    int8_t slotHint = -1) noexcept;
void ResetAllFastPlaceholderPoolsLocked() noexcept;
bool HasNonFastPlaceholderPools() noexcept;
void UpdateVirtualBoundsLocked(XMemState& state) noexcept;
bool IsOutsideVirtualBoundsLockFree(const XMemState& state, uintptr_t addr) noexcept;
// Lock-free: true when QueryUmaRangeSlowLocked could still change the fast-path answer
// (address inside a non-fast pool, or an unmapped fast-pool range whose size could match
// a non-fast peer). Conservative on seqlock contention.
bool NeedsSlowUmaQueryLockFree(
    const XMemState& state, uintptr_t addr, SIZE_T bytes, DWORD fastResult, SIZE_T fastPoolSize) noexcept;
bool AreBothOutsideVirtualBoundsLockFree(const XMemState& state, uintptr_t addrA, uintptr_t addrB) noexcept;
void UpdateWriteWatchBoundsLocked(XMemState& state) noexcept;
bool IsOutsideWriteWatchContainmentBoundsLockFree(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept;
bool IsOutsideWriteWatchOverlapBoundsLockFree(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept;
void RegisterWriteWatchRegion(
    XMemState& state, uintptr_t baseAddr, SIZE_T regionSize, bool fromVirtualAlloc) noexcept;
void UnregisterWriteWatchRegion(XMemState& state, uintptr_t baseAddr) noexcept;
void UnregisterOverlappingWriteWatchRegions(XMemState& state, uintptr_t start, SIZE_T size) noexcept;
const WriteWatchRegion* FindWriteWatchRegionLocked(
    const XMemState& state, uintptr_t startAddr, uintptr_t endAddr) noexcept;
void PruneStaleWriteWatchRegionIfFreed(XMemState& state, uintptr_t baseAddr) noexcept;
const PhysicalAllocChunk* FindPhysicalPageLocked(
    const XMemState& state,
    ULONG_PTR pfn,
    const PhysicalAllocChunk*& hint,
    ULONG_PTR& outIndex) noexcept;
PhysicalAllocChunk* FindPhysicalPageMutLocked(
    XMemState& state,
    ULONG_PTR pfn,
    PhysicalAllocChunk*& hint,
    ULONG_PTR& outIndex) noexcept;
DWORD QueryFastUmaRangeLockFree(
    UINT64 titleVa,
    SIZE_T bytes,
    UINT64* outCpuVa,
    bool* outUsedAlias = nullptr,
    SIZE_T* outPoolSize = nullptr) noexcept;

bool RegisterDemandCommitViewLocked(
    uintptr_t viewAddr,
    SIZE_T viewSize,
    UINT64 sectionOffset,
    DWORD viewProtect,
    SectionBlock* section) noexcept;
void UnregisterDemandCommitViewLocked(uintptr_t viewAddr) noexcept;
void ResetAllDemandCommitViewsLocked() noexcept;
bool IsCommitPressureError(DWORD win32Error) noexcept;

const KernelMemoryApi& Api() noexcept;
PVOID AllocVirtualInXboxRange(const KernelMemoryApi& api, SIZE_T size, ULONG allocType,
                             ULONG protect, SIZE_T alignment, ULONGLONG xmemFlags) noexcept;
uintptr_t XboxAddressCeiling(ULONGLONG xmemFlags) noexcept;
SIZE_T ResolvePhysicalPageSize(DWORD flFlags) noexcept;
DWORD SanitizeWin32Protect(DWORD flProtect, bool allowGuard, bool defaultReadWriteIfZero) noexcept;
DWORD FileMapAccessFromProtect(DWORD win32Protect) noexcept;

void InstallTransientSplitVeh() noexcept;
void RemoveTransientSplitVeh() noexcept;

XMemState& State();
void ShutdownAndDestroyState() noexcept;

UINT64 PhysicalMappingTraceOffset() noexcept;
bool CoversMappingTraceOffset(const XMemState& state, const ActiveMappingRecord& mapping, UINT64 offset) noexcept;
bool TakePhysicalTraceSlot(std::atomic<unsigned>& budget) noexcept;
MemoryStatusSnapshot ReadMemoryStatusSnapshot() noexcept;
void TracePhysicalAllocation(bool success, const char* operation, const void* caller, ULONGLONG flags,
                             ULONG_PTR count, SIZE_T pageSize, SIZE_T logicalBytes, SIZE_T sectionBytes,
                             DWORD viewProtect, DWORD sectionProtect, DWORD error) noexcept;
void TracePhysicalMapFailure(const XMemState& state, const MapRequest& request, uintptr_t address,
                             const PhysicalPageRecord* page, const MapFailure& failure,
                             const MapFailure& earlier = {}) noexcept;
void TracePhysicalMappingLocked(const XMemState& state, const char* event,
                                const ActiveMappingRecord& mapping, const MapRequest* request = nullptr) noexcept;

// --- xmem_placeholder.cpp ---
std::map<uintptr_t, ActiveMappingRecord>::const_iterator FindMappingContainingLocked(
    const XMemState& state, uintptr_t addr) noexcept;
// Single owners of activeMappings mutation: keep the per-section reverse index in sync.
ActiveMappingRecord& RecordActiveMappingLocked(XMemState& state, ActiveMappingRecord record);
void EraseActiveMappingLocked(
    XMemState& state, std::map<uintptr_t, ActiveMappingRecord>::iterator it) noexcept;
// Visits every mapped view overlapping [sectionOffset, sectionOffset + bytes) of section.
template <class Fn>
void ForEachSectionViewLocked(
    const XMemState& state, const SectionBlock* section, UINT64 sectionOffset, UINT64 bytes, Fn&& fn) {
    const auto idx = state.sectionViews.find(section);
    if (idx == state.sectionViews.end() || bytes == 0u) {
        return;
    }
    const UINT64 end = sectionOffset + bytes;
    const UINT64 lo = sectionOffset > idx->second.maxViewSize ? sectionOffset - idx->second.maxViewSize : 0u;
    for (auto it = idx->second.byOffset.lower_bound(lo);
         it != idx->second.byOffset.end() && it->first < end; ++it) {
        const UINT64 viewEnd = it->first + static_cast<UINT64>(it->second.viewSize);
        if (viewEnd > sectionOffset) {
            fn(it->first, it->second);
        }
    }
}
PlaceholderRegion* FindEnclosingPlaceholderRegionLocked(
    XMemState& state, uintptr_t addr, SIZE_T size) noexcept;
void CoalesceAdjacentFreeSegmentsLocked(
    PlaceholderRegion& region,
    std::map<uintptr_t, PlaceholderSegment>::iterator it) noexcept;
bool UnmapFullViewLocked(
    XMemState& state,
    uintptr_t targetAddr,
    bool coalesceFreed = true,
    bool allowDefer = false) noexcept;
bool UnmapFullViewByIterLocked(
    XMemState& state,
    std::map<uintptr_t, ActiveMappingRecord>::iterator mapIt,
    bool coalesceFreed = true,
    bool allowDefer = false) noexcept;
bool PreparePlaceholderSlotInRegionLocked(
    XMemState& state,
    PlaceholderRegion& region,
    uintptr_t targetAddr,
    SIZE_T slotSize,
    MapFailure& failure,
    std::map<uintptr_t, PlaceholderSegment>::iterator* outSegIt = nullptr) noexcept;
ExternalPrepResult PrepareExternalPlaceholderSlotLocked(
    XMemState& state,
    uintptr_t targetAddr,
    SIZE_T slotSize,
    ExternalPlaceholderSplitInfo& splitInfo,
    MapFailure& failure) noexcept;
bool UnmapRangeLocked(
    XMemState& state,
    uintptr_t rangeStart,
    uintptr_t rangeEnd,
    MapFailure& failure,
    bool coalesceFreed = true,
    bool allowDefer = false) noexcept;
bool CanCoalesceResolvedIntoRun(
    const ResolvedPhysPage& runStart,
    const ResolvedPhysPage& candidate,
    ULONG_PTR offsetPages) noexcept;
ULONG_PTR ClampCoalescedRunLengthLocked(
    XMemState& state,
    uintptr_t targetAddr,
    SIZE_T pageSize,
    ULONG_PTR maxPages) noexcept;
SIZE_T ResolveUnmapPageSizeLocked(
    XMemState& state,
    uintptr_t addr,
    SIZE_T hintPageSize) noexcept;
bool UnmapContiguousPagesLocked(
    XMemState& state,
    uintptr_t& curAddr,
    ULONG_PTR pageCount,
    SIZE_T hintPageSize,
    const char* apiName,
    const void* caller,
    const ULONG_PTR* pageArray,
    ULONG_PTR totalCount,
    ULONG_PTR startIndex,
    ULONG_PTR mappedPages,
    ULONG_PTR mappedViews,
    MapFailure& outFailure) noexcept;
ULONG_PTR UnmapScatterZeroRunLocked(
    XMemState& state,
    PVOID* VirtualAddresses,
    ULONG_PTR NumberOfPages,
    ULONG_PTR startIndex,
    const ULONG_PTR* pageArray,
    const ResolvedPhysPage* pages,
    SIZE_T hintPageSize,
    const char* apiName,
    const void* caller,
    ULONG_PTR mappedPages,
    ULONG_PTR mappedViews,
    MapFailure& outFailure) noexcept;

// --- xmem_physical.cpp ---
bool MapContiguousRunLocked(
    XMemState& state,
    uintptr_t targetAddr,
    const PhysicalPageRecord& firstPage,
    ULONG_PTR runPages,
    const MapRequest* request,
    MapFailure& outFailure,
    bool commitOnMap = true,
    PlaceholderRegion* knownRegion = nullptr,
    bool bumpMappingGen = true) noexcept;

// --- xmem_virtual.cpp ---
void ReconcileVirtualRegionsLocked(XMemState& state) noexcept;
void EraseOverlappingRegionsLocked(XMemState& state, uintptr_t start, SIZE_T size) noexcept;

} // namespace pc_compat::xmem
