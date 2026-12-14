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
#include "../common/page_audit_ring.h"
#include "xmem_write_watch.h"
#include "xmem_region_metadata.h"
#include "xmem_defer_unmap.h"

#include <algorithm>
#include <array>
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
inline constexpr UINT64 kXMemXsxGpuOptLimitMiB = 10240ull;
inline constexpr UINT64 kXMemMinGpuOptBudgetMiB = 3584ull;
inline constexpr SIZE_T kMinAllocAlignment = 64u;
inline constexpr SIZE_T kMaxAllocAlignment = kPage2MiB;
inline constexpr SIZE_T kMaxCoalescedViewBytes = 64u * 1024u * 1024u;
inline constexpr SIZE_T kDemandCommitBulkMapThresholdBytes = 128u * 1024u * 1024u;
inline constexpr SIZE_T kDemandCommitVehChunkBytes = 2u * 1024u * 1024u;
inline constexpr uintptr_t kXbox40BitMaxEnd = 0x000000FFFFFFFFFFull;
// Translated flat-memory page directory covers 2^21 x 64 KiB pages = 128 GiB [0, 2^37).
// Keep unconstrained title allocations below this ceiling so raw-address shaders never clamp to 0.
inline constexpr uintptr_t kXboxGraphicsDirectoryMaxEnd = 0x0000001FFFFFFFFFull;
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
inline constexpr DWORD kXboxXMemBandwidthMask = 0x00000380u;

constexpr bool IsGpuOptimalBandwidthFlags(ULONGLONG flags) noexcept {
    const ULONGLONG bw = flags & static_cast<ULONGLONG>(kXboxXMemBandwidthMask);
    return bw == kXboxXMemGpuOptBwReq || bw == kXboxXMemGpuOptBwPref;
}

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

// Official GDKX 261000 XALLOC_PAGESIZE_* constants (xbox/include/xmem.h).
inline constexpr uint32_t kXAllocPageSize4Kb = 0u;
inline constexpr uint32_t kXAllocPageSize64Kb = 1u;
inline constexpr uint32_t kXAllocPageSize2Mb = 2u;

// Official GDKX 261000 XALLOC_MEMTYPE_* constants (xbox/include/xmem.h).
inline constexpr uint32_t kXAllocMemTypeHeapCacheable = 0x0u;
inline constexpr uint32_t kXAllocMemTypeGraphicsWriteCombine = 0x1u;
inline constexpr uint32_t kXAllocMemTypeGraphicsWriteCombineGpuReadOnly = 0x2u;
inline constexpr uint32_t kXAllocMemTypeGraphicsCacheable = 0x3u;
inline constexpr uint32_t kXAllocMemTypeGraphicsCacheableNonCoherentGpuReadOnly = 0x4u;
inline constexpr uint32_t kXAllocMemTypeGraphicsCommandBufferWriteCombine = 0x5u;
inline constexpr uint32_t kXAllocMemTypeGraphicsCommandBufferCacheable = 0x6u;
inline constexpr uint32_t kXAllocMemTypePhysicalCacheable = 0x7u;
inline constexpr uint32_t kXAllocMemTypePhysicalWriteCombine = 0x8u;
inline constexpr uint32_t kXAllocMemTypePhysicalUncached = 0x9u;
inline constexpr uint32_t kXAllocMemTypeGraphicsGpuUncached = 0xAu;
inline constexpr uint32_t kXAllocMemTypeGraphicsShaderCacheableNonCoherent = 0xBu;
inline constexpr uint32_t kXAllocMemTypeGraphicsExecutableWriteCombine = 0xCu;

// Official GDKX 261000 XALLOC_ALIGNMENT_* bit-encoded log2 values (xbox/include/xmem.h).
inline constexpr uint32_t kXAllocAlignmentAny = 0x0u;
inline constexpr uint32_t kXAllocAlignment4 = 0x2u;
inline constexpr uint32_t kXAllocAlignment8 = 0x3u;
inline constexpr uint32_t kXAllocAlignment16 = 0x4u;
inline constexpr uint32_t kXAllocAlignment32 = 0x5u;
inline constexpr uint32_t kXAllocAlignment64 = 0x6u;
inline constexpr uint32_t kXAllocAlignment128 = 0x7u;
inline constexpr uint32_t kXAllocAlignment256 = 0x8u;
inline constexpr uint32_t kXAllocAlignment512 = 0x9u;
inline constexpr uint32_t kXAllocAlignment1K = 0xAu;
inline constexpr uint32_t kXAllocAlignment2K = 0xBu;
inline constexpr uint32_t kXAllocAlignment4K = 0xCu;
inline constexpr uint32_t kXAllocAlignment8K = 0xDu;
inline constexpr uint32_t kXAllocAlignment16K = 0xEu;
inline constexpr uint32_t kXAllocAlignment32K = 0xFu;
inline constexpr uint32_t kXAllocAlignment64K = 0x10u;
inline constexpr uint32_t kXAllocAlignment128K = 0x11u;
inline constexpr uint32_t kXAllocAlignment256K = 0x12u;
inline constexpr uint32_t kXAllocAlignment512K = 0x13u;

// Official GDKX 261000 XALLOC_ATTRIBUTES layout (xbox/include/xmem.h):
//   bits [13:0]  ObjectType          (14 bits)
//   bits [15:14] PageSize            (2 bits: 0=4KB, 1=64KB, 2=2MB)
//   bits [23:16] AllocatorId         (8 bits)
//   bits [28:24] Alignment           (5 bits: 0=any, N>=2 -> 1<<N bytes, up to 0x13=512KB)
//   bits [32:29] MemoryType          (4 bits: XALLOC_MEMTYPE_*, 0=HEAP_CACHEABLE)
//   bit  [33]    Address32BitMapping (1 bit)
//   bits [63:34] reserved            (30 bits)
constexpr bool IsGraphicsAllocMemType(uint32_t memType) noexcept {
    switch (memType) {
    case kXAllocMemTypeGraphicsWriteCombine:
    case kXAllocMemTypeGraphicsWriteCombineGpuReadOnly:
    case kXAllocMemTypeGraphicsCacheable:
    case kXAllocMemTypeGraphicsCacheableNonCoherentGpuReadOnly:
    case kXAllocMemTypeGraphicsCommandBufferWriteCombine:
    case kXAllocMemTypeGraphicsCommandBufferCacheable:
    case kXAllocMemTypeGraphicsGpuUncached:
    case kXAllocMemTypeGraphicsShaderCacheableNonCoherent:
    case kXAllocMemTypeGraphicsExecutableWriteCombine:
        return true;
    default:
        // XALLOC_MEMTYPE_HEAP_CACHEABLE (0x0), XALLOC_MEMTYPE_PHYSICAL_* (0x7..0x9),
        // and reserved values (0xD..0xF) are CPU-domain memory types.
        return false;
    }
}

struct DecodedAllocAttributes {
    uint32_t objectType = 0;
    uint32_t pageSizeCode = 0;
    uint32_t allocatorId = 0;
    uint32_t alignCode = 0;
    uint32_t memType = 0;
    bool address32BitMapping = false;
    SIZE_T alignment = kMinAllocAlignment;
    bool isPhysical = false;
    bool isGraphics = false;
};

constexpr DecodedAllocAttributes DecodeAllocAttributes(ULONGLONG raw) noexcept {
    DecodedAllocAttributes d{};
    d.objectType = static_cast<uint32_t>(raw & 0x3FFFULL);
    d.pageSizeCode = static_cast<uint32_t>((raw >> 14u) & 0x3ULL);
    d.allocatorId = static_cast<uint32_t>((raw >> 16u) & 0xFFULL);
    d.alignCode = static_cast<uint32_t>((raw >> 24u) & 0x1FULL);
    d.memType = static_cast<uint32_t>((raw >> 29u) & 0xFULL);
    d.address32BitMapping = ((raw >> 33u) & 0x1ULL) != 0u;
    d.isPhysical = (d.memType != kXAllocMemTypeHeapCacheable);
    d.isGraphics = IsGraphicsAllocMemType(d.memType);

    SIZE_T alignment = kMinAllocAlignment;
    if (d.alignCode > 0u) {
        const SIZE_T decoded = SIZE_T{1} << d.alignCode;
        alignment = std::clamp<SIZE_T>(decoded, kMinAllocAlignment, kMaxAllocAlignment);
    }

    switch (d.pageSizeCode) {
    case kXAllocPageSize64Kb:
        alignment = (std::max)(alignment, kPage64KiB);
        break;
    case kXAllocPageSize2Mb:
        alignment = (std::max)(alignment, kPage2MiB);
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

constexpr ULONGLONG DeriveXMemFlagsForAlloc(const DecodedAllocAttributes& attrs) noexcept {
    ULONGLONG flags = attrs.address32BitMapping
        ? static_cast<ULONGLONG>(kXboxXMemGraphics32Bit)
        : static_cast<ULONGLONG>(attrs.isGraphics ? kXboxXMemGraphics : kXboxXMemCpu);
    // Only an explicit XALLOC_PAGESIZE_2MB request implies XMEM_2MB_ALIGN;
    // out-of-range alignCode (0x15..0x1F) clamped to 2 MiB must not fabricate it.
    if (attrs.pageSizeCode == kXAllocPageSize2Mb) {
        flags |= static_cast<ULONGLONG>(kXboxXMem2MbAlign);
    }
    return flags;
}

constexpr DWORD DeriveOriginalProtectForAlloc(uint32_t memType) noexcept {
    switch (memType) {
    case kXAllocMemTypeHeapCacheable:
        return PAGE_READWRITE;
    case kXAllocMemTypeGraphicsWriteCombine:
        return PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGraphicsReadWrite;
    case kXAllocMemTypeGraphicsWriteCombineGpuReadOnly:
        return PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGraphicsReadOnly;
    case kXAllocMemTypeGraphicsCacheable:
        return PAGE_READWRITE | kXboxPageGraphicsReadWrite | kXboxPageGraphicsCoherent;
    case kXAllocMemTypeGraphicsCacheableNonCoherentGpuReadOnly:
        return PAGE_READWRITE | kXboxPageGraphicsReadOnly;
    case kXAllocMemTypeGraphicsCommandBufferWriteCombine:
        return PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGraphicsExecuteRead;
    case kXAllocMemTypeGraphicsCommandBufferCacheable:
        return PAGE_READWRITE | kXboxPageGraphicsExecuteRead | kXboxPageGraphicsCoherent;
    case kXAllocMemTypePhysicalCacheable:
        return PAGE_READWRITE;
    case kXAllocMemTypePhysicalWriteCombine:
        return PAGE_READWRITE | PAGE_WRITECOMBINE;
    case kXAllocMemTypePhysicalUncached:
        return PAGE_READWRITE | PAGE_NOCACHE;
    case kXAllocMemTypeGraphicsGpuUncached:
        return PAGE_READWRITE | kXboxPageGraphicsReadWrite | kXboxPageGraphicsNoCache;
    case kXAllocMemTypeGraphicsShaderCacheableNonCoherent:
        return PAGE_READWRITE | kXboxPageGraphicsReadWrite;
    case kXAllocMemTypeGraphicsExecutableWriteCombine:
        return PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGraphicsExecuteRead;
    default:
        return PAGE_READWRITE;
    }
}

// Compile-time verification against GDKX 261000 XALLOC_ATTRIBUTES bit positions.
static_assert(DecodeAllocAttributes(0x3FFFULL).objectType == 0x3FFFu &&
              DecodeAllocAttributes(0x3FFFULL).pageSizeCode == 0u);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocPageSize64Kb} << 14u).alignment == kPage64KiB);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocPageSize2Mb} << 14u).alignment == kPage2MiB);
static_assert(DecodeAllocAttributes(ULONGLONG{0xABu} << 16u).allocatorId == 0xABu);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocAlignment4K} << 24u).alignment == kPage4KiB);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocAlignment64K} << 24u).alignment == kPage64KiB);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocAlignment512K} << 24u).alignment == (512u * 1024u));
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocMemTypeGraphicsWriteCombineGpuReadOnly} << 29u).memType ==
              kXAllocMemTypeGraphicsWriteCombineGpuReadOnly);
static_assert(DecodeAllocAttributes(ULONGLONG{kXAllocMemTypeGraphicsExecutableWriteCombine} << 29u).memType ==
              kXAllocMemTypeGraphicsExecutableWriteCombine);
static_assert(DecodeAllocAttributes(1ULL << 33u).address32BitMapping &&
              DecodeAllocAttributes(1ULL << 33u).memType == kXAllocMemTypeHeapCacheable);
static_assert(!DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalCacheable} << 29u).isGraphics &&
              DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalCacheable} << 29u)) == kXboxXMemCpu);
static_assert(!DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalWriteCombine} << 29u).isGraphics &&
              DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalWriteCombine} << 29u)) == kXboxXMemCpu);
static_assert(!DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalUncached} << 29u).isGraphics &&
              DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{kXAllocMemTypePhysicalUncached} << 29u)) == kXboxXMemCpu);
static_assert(!DecodeAllocAttributes(ULONGLONG{0xDu} << 29u).isGraphics &&
              DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{0xDu} << 29u)) == kXboxXMemCpu);
static_assert(!DecodeAllocAttributes(ULONGLONG{0xFu} << 29u).isGraphics &&
              DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{0xFu} << 29u)) == kXboxXMemCpu);
static_assert(DecodeAllocAttributes(ULONGLONG{0x15u} << 24u).alignment == kPage2MiB &&
              (DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{0x15u} << 24u)) & kXboxXMem2MbAlign) == 0u);
static_assert(DecodeAllocAttributes(ULONGLONG{0x1Fu} << 24u).alignment == kPage2MiB &&
              (DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{0x1Fu} << 24u)) & kXboxXMem2MbAlign) == 0u);
static_assert((DeriveXMemFlagsForAlloc(DecodeAllocAttributes(ULONGLONG{kXAllocPageSize2Mb} << 14u)) & kXboxXMem2MbAlign) != 0u);
static_assert(!IsGpuOptimalBandwidthFlags(kXboxXMemStdBwReq) &&
              !IsGpuOptimalBandwidthFlags(kXboxXMemStdBwPref) &&
              IsGpuOptimalBandwidthFlags(kXboxXMemGpuOptBwReq) &&
              IsGpuOptimalBandwidthFlags(kXboxXMemGpuOptBwPref));
static_assert(DeriveOriginalProtectForAlloc(kXAllocMemTypeGraphicsWriteCombineGpuReadOnly) ==
              (PAGE_READWRITE | PAGE_WRITECOMBINE | kXboxPageGraphicsReadOnly));
static_assert(DeriveOriginalProtectForAlloc(kXAllocMemTypePhysicalUncached) == (PAGE_READWRITE | PAGE_NOCACHE));

enum class AllocBackend : uint8_t {
    AlignedHeap = 0,
    VirtualAllocPage = 1,
};

struct HeapAllocRecord {
    void* rawBase = nullptr;
    SIZE_T trackedBytes = 0;
    ULONGLONG attributes = 0;
    AllocBackend backend = AllocBackend::AlignedHeap;
    bool isPhysical = false;
    bool hasWriteWatch = false;
};

inline constexpr uint32_t kSectionEpochChunkShift = 22u; // 4 MiB per chunk
inline constexpr size_t kSectionEpochChunkBytes = size_t{1} << kSectionEpochChunkShift;
inline constexpr UINT32 kSectionEpochMaxQueryChunks = 64u; // Up to 256 MiB contiguous section span

uint64_t ReadSectionEpochRangeSum(
    uint32_t sectionSlotId, UINT32 firstChunk, UINT32 chunkCount) noexcept;

struct SectionBlock {
    static constexpr size_t kGuardPagesPerChunk = kSectionEpochChunkBytes / kPage64KiB;
    struct GuardPageEpochChunk {
        std::array<uint64_t, kGuardPagesPerChunk> pageEpochs;
    };
    using GuardEpochChunkSlot = std::atomic<GuardPageEpochChunk*>;

    HANDLE handle = nullptr;
    SIZE_T totalBytes = 0;
    bool demandCommit = false;
    uint32_t sectionSlotId = 0u;
    size_t commitBitmapWords = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> committedPages;
    std::atomic<uint64_t> committedPageCount{0};
    std::atomic<uint8_t*> persistentView{nullptr};
    std::mutex viewInitMutex;
    UINT64 physicalFreeSerial = 0ull; // Guarded by XMemState::physicalLock.
    // The 4 MiB range token ABI stays lock-free. Exact 64 KiB epochs are only
    // allocated in chunks queried by read-only page guards.
    mutable std::atomic<GuardEpochChunkSlot*> guardEpochChunks{nullptr};
    uint64_t guardBulkMapEpoch = 0ull;

    SectionBlock(HANDLE h, SIZE_T bytes, bool isDemandCommit = false) noexcept;
    ~SectionBlock() noexcept;

    SectionBlock(const SectionBlock&) = delete;
    SectionBlock& operator=(const SectionBlock&) = delete;

    void BumpPageMapEpoch(UINT64 sectionOffset, SIZE_T byteCount) noexcept;
    uint64_t QueryPageMapEpoch(UINT64 sectionOffset) const noexcept;
    size_t GuardEpochChunkCount() const noexcept {
        return totalBytes / kSectionEpochChunkBytes + (totalBytes % kSectionEpochChunkBytes != 0u);
    }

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

void SnapshotSectionAccounting(XMEM_COMPAT_MEMORY_ACCOUNTING& out) noexcept;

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
    UINT64 viewSerial = 0ull;
};

using ActiveMappingTable = std::map<uintptr_t, ActiveMappingRecord>;

struct PoolPageSlot {
    ActiveMappingTable::const_iterator view;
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
    // The ordered record owns PFN, section and protection data. An empty
    // slot is authoritative only when mixed-size and external views are excluded.
    std::vector<PoolPageSlot> mappedPageSlots;
    size_t unindexedViewCount = 0u;
};

// Reverse index entry: one mapped view of a section.
struct SectionViewRef {
    uintptr_t viewAddr = 0;
    SIZE_T viewSize = 0;
};

struct SectionViewEntry {
    UINT64 sectionStart = 0;
    UINT64 sectionEnd = 0;
    uintptr_t viewAddr = 0;
    SIZE_T viewSize = 0;
};

// Per-section incremental reverse index (section offset -> views).
// Eliminates O(N) scans and O(N) rebuilds on giant multi-GiB sections during
// world streaming:
// - Tier 0 (smallBuckets,  256 KiB): views <= 1 MiB  (64 KiB view = 1 bucket)
// - Tier 1 (mediumBuckets,  16 MiB): views <= 64 MiB (2 MiB view = 1 bucket)
// - Tier 2 (largeViews, flat vector): views > 64 MiB (e.g. whole-section Pool C)
// Mutated exclusively under state.mappingLock unique; queried directly under
// state.mappingLock shared with zero secondary locks and zero rebuilds.
struct SectionViewIndex {
    static constexpr unsigned kSmallBucketShift = 18u; // 256 KiB
    static constexpr SIZE_T kSmallViewMaxBytes = 1024u * 1024u; // 1 MiB
    static constexpr size_t kMaxSmallBuckets = 65536u; // up to 16 GiB

    static constexpr unsigned kMediumBucketShift = 24u; // 16 MiB
    static constexpr SIZE_T kMediumViewMaxBytes = 64u * 1024u * 1024u; // 64 MiB
    static constexpr size_t kMaxMediumBuckets = 4096u; // up to 64 GiB

    std::vector<std::vector<SectionViewEntry>> smallBuckets;
    std::vector<std::vector<SectionViewEntry>> mediumBuckets;
    std::vector<SectionViewEntry> largeViews;
    size_t totalViews = 0;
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
    bool fromXMemAlloc = false;
    uint8_t allocMemoryType = XMEM_COMPAT_MEMORY_TYPE_NONE;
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
    //   mappingLock -> virtualRegionLock -> physicalLock -> heapShards[0..31] -> writeWatchLock
    //   deferredUnmap.lock_ is a leaf lock below mappingLock (worker never takes mappingLock/physicalLock).
    mutable SrwLock mappingLock;
    mutable SrwLock virtualRegionLock;
    mutable SrwLock physicalLock;
    mutable SrwLock writeWatchLock;

    HeapAllocShard heapShards[kHeapAllocShardCount]{};
    DeferredUnmapQueue deferredUnmap;
    std::vector<PhysicalAllocChunk> physicalChunks;
    std::map<uintptr_t, PlaceholderRegion> placeholderRegions;
    ActiveMappingTable activeMappings;
    UINT64 nextViewSerial = 0ull; // Guarded by mappingLock and never reset on unmap.
    // Reverse index of activeMappings by backing section; maintained only through
    // RecordActiveMappingLocked / EraseActiveMappingLocked (guarded by mappingLock).
    std::unordered_map<const SectionBlock*, SectionViewIndex> sectionViews;
    std::map<uintptr_t, VirtualRegionRecord> virtualRegions;
    std::map<uintptr_t, WriteWatchRegion> writeWatchRegions;
    std::unordered_map<ULONG_PTR, uintptr_t> poolAPfnToVa;

    // Under virtualRegionLock. Untracked XMemVirtualQuery calls skip the lock.
    std::atomic<uint64_t> virtualBoundsSeq{0};
    std::atomic<uintptr_t> virtualBoundsMin{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> virtualBoundsMax{0};
    // Under mappingLock. Lets QueryUmaRange exclude non-fast pools without
    // acquiring either region lock, independent of virtual allocation writes.
    std::atomic<uint64_t> nonFastPlaceholderBoundsSeq{0};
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
    std::atomic<uint64_t> externalActiveMappingCount{0ull};
    std::atomic<uintptr_t> externalActiveMinBase{(std::numeric_limits<uintptr_t>::max)()};
    std::atomic<uintptr_t> externalActiveMaxEnd{0u};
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

// One half-open VA interval that was actively mapped on entry to
// UnmapRangeLocked and is no longer mapped on exit. Only populated when the
// caller supplies an output vector; ranges are appended in ascending order.
struct LostRange {
    uintptr_t begin = 0;
    uintptr_t end = 0;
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
extern std::atomic<uint64_t> g_xmemMappingBatchSeq;
extern std::atomic<uint64_t> g_xmemPhysicalFreeSeq;

// Bounded by the 32-bit active/peer masks. Titles reserve more than 16 placeholder
// pools; overflowing pools force every alias query onto the mappingLock slow path.
inline constexpr size_t kMaxFastPlaceholderPools = 32u;
static_assert(kMaxFastPlaceholderPools <= 32u, "fast-pool masks are uint32_t");
static_assert((kMaxFastPlaceholderPools & (kMaxFastPlaceholderPools - 1u)) == 0u,
              "fast-pool MRU indexing requires a power-of-two table");

void BumpMappingGeneration() noexcept;

// Hold mappingLock exclusively through Finish(). Stable readers reject the
// in-flight transaction and the thread publishes its writes at one generation.
class ScopedMappingBatch {
public:
    ScopedMappingBatch() noexcept;
    ~ScopedMappingBatch() noexcept { Finish(); }
    ScopedMappingBatch(const ScopedMappingBatch&) = delete;
    ScopedMappingBatch& operator=(const ScopedMappingBatch&) = delete;

    void Finish() noexcept;
    uint64_t PublishedDelta() const noexcept { return bumpCount_ != 0u; }
    uint64_t CoalescedBumps() const noexcept { return bumpCount_ - PublishedDelta(); }

private:
    friend void BumpMappingGeneration() noexcept;
    uint64_t bumpCount_ = 0;
};
int8_t RegisterFastPlaceholderPoolLocked(
    XMemState& state,
    uintptr_t baseAddr,
    SIZE_T totalSize) noexcept;
void UnregisterFastPlaceholderPoolLocked(uintptr_t baseAddr) noexcept;
void NoteNonFastPlaceholderPoolAddedLocked() noexcept;
void NoteNonFastPlaceholderPoolRemovedLocked() noexcept;
void NoteExternalActiveMappingInsertedLocked(
    XMemState& state, uintptr_t viewAddr, SIZE_T viewSize, bool incrementCount) noexcept;
void RecomputeExternalActiveMappingBoundsLocked(XMemState& state) noexcept;
bool IsRangeDisjointFromAllMappedAndPlaceholdersLockFree(
    const XMemState& state, uintptr_t start, uintptr_t end) noexcept;
void FinalizeEmptyDeferredRegionsUnlocking(XMemState& state, SrwUniqueLock& mapGuard) noexcept;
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
void NotePlaceholderPoolMappingMutated(uintptr_t ownerRegionBase, int8_t slotHint = -1) noexcept;
void NoteAliasTopologyMutated() noexcept;
UINT64 QueryLogicalPoolPeerGenerationLockFree(UINT64 address) noexcept;
void UpdateVirtualBoundsLocked(XMemState& state) noexcept;
void UpdateNonFastPlaceholderBoundsLocked(XMemState& state) noexcept;
bool IsOutsideVirtualBoundsLockFree(const XMemState& state, uintptr_t addr) noexcept;
// Lock-free: true when QueryUmaRangeSlowLocked could still change the fast-path answer
// (address inside a non-fast pool, or an unmapped fast-pool range whose size could match
// a non-fast peer). Conservative on seqlock contention.
bool NeedsSlowUmaQueryLockFree(
    const XMemState& state, uintptr_t addr, SIZE_T bytes, DWORD fastResult, SIZE_T fastPoolSize) noexcept;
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

inline bool IsPrivateVirtualRecordLive(
    uintptr_t expectedBase,
    DWORD expectedOrigProtect,
    bool isFromXMemAlloc,
    const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    if (mbi.State == MEM_FREE ||
        reinterpret_cast<uintptr_t>(mbi.AllocationBase) != expectedBase ||
        mbi.Type != MEM_PRIVATE) {
        return false;
    }
    const DWORD origBaseProt = isFromXMemAlloc
        ? PAGE_READWRITE
        : (SanitizeWin32Protect(expectedOrigProtect, false, false) & 0xFFu);
    if (mbi.State == MEM_RESERVE &&
        mbi.AllocationProtect == PAGE_NOACCESS &&
        origBaseProt != PAGE_NOACCESS) {
        return false;
    }
    return true;
}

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
ActiveMappingTable::const_iterator FindMappingContainingLocked(
    const XMemState& state, uintptr_t addr, uintptr_t* unmappedEnd = nullptr) noexcept;
ActiveMappingTable::const_iterator FindPoolMappingContainingLocked(
    const XMemState& state, uintptr_t addr) noexcept;
const PlaceholderRegion* FindPlaceholderRegionContainingLocked(
    const XMemState& state, uintptr_t addr) noexcept;
ActiveMappingTable::const_iterator FindPoolMappingContainingLocked(
    const XMemState& state, uintptr_t addr, const PlaceholderRegion* pool,
    uintptr_t& unmappedEnd) noexcept;
// Single owners of activeMappings mutation: keep the pool and section indexes in sync.
ActiveMappingRecord& RecordActiveMappingLocked(XMemState& state, ActiveMappingRecord record);
void EraseActiveMappingLocked(
    XMemState& state, std::map<uintptr_t, ActiveMappingRecord>::iterator it) noexcept;
// Visits every mapped view overlapping [sectionOffset, sectionOffset + bytes) of section
// exactly once in O(buckets touched + hits), with zero rebuilds and zero extra locks.
template <class Fn>
void ForEachSectionViewLocked(
    const XMemState& state, const SectionBlock* section, UINT64 sectionOffset, UINT64 bytes, Fn&& fn) {
    const auto idx = state.sectionViews.find(section);
    if (idx == state.sectionViews.end() || bytes == 0u || idx->second.totalViews == 0u) {
        return;
    }
    const UINT64 end = (bytes <= (std::numeric_limits<UINT64>::max)() - sectionOffset)
        ? (sectionOffset + bytes)
        : (std::numeric_limits<UINT64>::max)();
    const UINT64 lastByte = (end > sectionOffset) ? (end - 1ull) : sectionOffset;
    const auto& secIndex = idx->second;

    const auto scanBuckets = [&](const std::vector<std::vector<SectionViewEntry>>& buckets,
                                 unsigned shift) {
        if (buckets.empty()) {
            return;
        }
        const UINT64 firstB64 = sectionOffset >> shift;
        if (firstB64 >= static_cast<UINT64>(buckets.size())) {
            return;
        }
        const size_t firstB = static_cast<size_t>(firstB64);
        const UINT64 lastB64 = lastByte >> shift;
        const size_t lastB = (lastB64 < static_cast<UINT64>(buckets.size()))
            ? static_cast<size_t>(lastB64)
            : (buckets.size() - 1u);
        for (size_t b = firstB; b <= lastB; ++b) {
            const auto& vec = buckets[b];
            if (vec.empty()) {
                continue;
            }
            const UINT64 bucketStart = static_cast<UINT64>(b) << shift;
            const bool dedupPrev = (b > firstB);
            for (const auto& e : vec) {
                if (dedupPrev && e.sectionStart < bucketStart) {
                    continue;
                }
                if (e.sectionStart < end && e.sectionEnd > sectionOffset) {
                    fn(e.sectionStart, SectionViewRef{e.viewAddr, e.viewSize});
                }
            }
        }
    };

    scanBuckets(secIndex.smallBuckets, SectionViewIndex::kSmallBucketShift);
    scanBuckets(secIndex.mediumBuckets, SectionViewIndex::kMediumBucketShift);
    for (const auto& e : secIndex.largeViews) {
        if (e.sectionStart < end && e.sectionEnd > sectionOffset) {
            fn(e.sectionStart, SectionViewRef{e.viewAddr, e.viewSize});
        }
    }
}
PlaceholderRegion* FindEnclosingPlaceholderRegionLocked(
    XMemState& state, uintptr_t addr, SIZE_T size) noexcept;
void CoalesceAdjacentFreeSegmentsLocked(
    PlaceholderRegion& region,
    std::map<uintptr_t, PlaceholderSegment>::iterator it) noexcept;
void CoalesceUnmappedSegmentLocked(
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
    bool allowDefer = false,
    std::vector<LostRange>* outLostRanges = nullptr) noexcept;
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
    PlaceholderRegion* knownRegion = nullptr) noexcept;

// --- xmem_virtual.cpp ---
// These helpers can retire both virtual metadata and managed placeholders.
// Hold mappingLock and virtualRegionLock exclusively, in that order.
void ReconcileVirtualRegionsLocked(XMemState& state) noexcept;
void EraseOverlappingRegionsLocked(XMemState& state, uintptr_t start, SIZE_T size) noexcept;

} // namespace pc_compat::xmem
