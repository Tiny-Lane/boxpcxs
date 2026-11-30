#pragma once

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace pc_compat {

inline constexpr UINT64 kMaxSingleUploadBytes = 64ull * 1024ull * 1024ull;

// Resolve Xbox dual-mapped virtual alias pools (e.g. GPU Pool B -> mapped CPU Pool A) via xmem.dll.
inline UINT64 TranslateScarlettUmaAlias(UINT64 titleAddress) noexcept
{
    if (titleAddress == 0ull) {
        return 0ull;
    }
    using TranslateAliasFn = UINT64(WINAPI*)(UINT64);
    static std::atomic<TranslateAliasFn> s_fn{nullptr};
    TranslateAliasFn fn = s_fn.load(std::memory_order_acquire);
    if (!fn) {
        HMODULE hXmem = GetModuleHandleW(L"xmem.dll");
        if (hXmem) {
            fn = reinterpret_cast<TranslateAliasFn>(
                GetProcAddress(hXmem, "XMemCompatTranslateAliasAddress"));
            if (fn) {
                s_fn.store(fn, std::memory_order_release);
            }
        }
    }
    return fn ? fn(titleAddress) : titleAddress;
}

namespace uma_upload_detail {

inline constexpr bool IsReadableProtect(DWORD protect) noexcept
{
    if ((protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    switch (protect & 0xFFu) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

struct UmaVirtualRegion {
    uintptr_t begin = 0u;
    uintptr_t end = 0u;
    DWORD state = 0u;
    bool readable = false;
};

// Shared VirtualQuery segment validation for contiguous probes and sparse reads.
inline bool QueryUmaVirtualRegion(uintptr_t cursor, UmaVirtualRegion& out) noexcept
{
    out = {};
    MEMORY_BASIC_INFORMATION mbi{};
    if (!::VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) return false;
    out.state = mbi.State;
    out.begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (!mbi.RegionSize || mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - out.begin)
        return false;
    out.end = out.begin + mbi.RegionSize;
    if (cursor < out.begin || cursor >= out.end) return false;
    out.readable = mbi.State == MEM_COMMIT && IsReadableProtect(mbi.Protect);
    return true;
}

inline LONG FilterUmaAccessException(DWORD code) noexcept
{
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ||
           code == EXCEPTION_GUARD_PAGE
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

inline __declspec(noinline) bool CopyUmaBytesGuarded(const void* src, void* dst, SIZE_T bytes) noexcept
{
    __try {
        std::memcpy(dst, src, bytes);
        return true;
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

inline __declspec(noinline) bool ScanUmaBytesGuarded(const std::byte* src, SIZE_T bytes, bool& outHasNonZero) noexcept
{
    __try {
        SIZE_T offset = 0u;
        for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
            UINT64 word;
            std::memcpy(&word, src + offset, sizeof(word));
            if (word != 0ull) {
                outHasNonZero = true;
                return true;
            }
        }
        for (; offset < bytes; ++offset) {
            if (src[offset] != std::byte{0}) {
                outHasNonZero = true;
                return true;
            }
        }
        return true;
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

using XMemQueryUmaRangeFn = DWORD(WINAPI*)(UINT64 titleVa, SIZE_T bytes, UINT64* outCpuVa);

struct XMemUmaApi {
    XMemQueryUmaRangeFn queryUmaRange = nullptr;
};

inline XMemUmaApi ResolveXMemUmaApi() noexcept
{
    static std::atomic<XMemQueryUmaRangeFn> s_queryFn{nullptr};
    static std::atomic<HMODULE> s_checkedModule{nullptr};

    XMemQueryUmaRangeFn q = s_queryFn.load(std::memory_order_acquire);
    if (q) {
        return XMemUmaApi{q};
    }

    HMODULE hXmem = ::GetModuleHandleW(L"xmem.dll");
    if (!hXmem || hXmem == s_checkedModule.load(std::memory_order_acquire)) {
        return XMemUmaApi{nullptr};
    }

    q = reinterpret_cast<XMemQueryUmaRangeFn>(::GetProcAddress(hXmem, "XMemCompatQueryUmaRange"));
    if (q) {
        s_queryFn.store(q, std::memory_order_release);
    }
    s_checkedModule.store(hXmem, std::memory_order_release);
    return XMemUmaApi{q};
}

struct UmaIntervalCacheEntry {
    uintptr_t regionBase = 0u;
    uintptr_t regionEnd = 0u;
    DWORD state = 0u;
    uint32_t hitsRemaining = 0u;
    bool readable = false;
};

inline constexpr size_t kUmaIntervalCacheSize = 512u;
inline constexpr uint32_t kUmaIntervalCacheMaxHits = 65536u;

inline UmaIntervalCacheEntry* ThreadUmaIntervalCache() noexcept
{
    thread_local UmaIntervalCacheEntry s_cache[kUmaIntervalCacheSize]{};
    return s_cache;
}

inline size_t UmaIntervalCacheIndex(uintptr_t addr) noexcept
{
    return static_cast<size_t>((addr >> 16u) & (kUmaIntervalCacheSize - 1u));
}

inline void InvalidateUmaIntervalCacheSlot(uint64_t va) noexcept
{
    auto* cache = ThreadUmaIntervalCache();
    UmaIntervalCacheEntry& entry = cache[UmaIntervalCacheIndex(static_cast<uintptr_t>(va))];
    entry.regionBase = 0u;
    entry.regionEnd = 0u;
    entry.state = 0u;
    entry.readable = false;
    entry.hitsRemaining = 0u;
}

} // namespace uma_upload_detail

namespace uma_upload {

struct UmaRangeProbeResult {
    // Starting page VirtualQuery state (Tier 2) or xmem placeholder pool state (Tier 1).
    // For partially committed Tier-2 ranges (MEM_COMMIT start followed by MEM_RESERVE),
    // state remains MEM_COMMIT with readable == false.
    DWORD state = 0;
    bool readable = false;
    uint64_t cpuVa = 0;
};

// Zero-exception, two-tier UMA range validator:
//   Tier 2 (checked first on hot path): Thread-local 512-slot direct-mapped
//           VirtualQuery interval cache for non-placeholder VAs (only caches
//           readable MEM_COMMIT regions where Tier 1 returned 0, so placeholder
//           pools never enter Tier 2 and VirtualProtect(NOACCESS -> READONLY)
//           transitions take effect immediately; concurrent unmaps/protects
//           are caught by SEH and invalidate the slot).
//   Tier 1: Lock-free O(1) xmem.dll placeholder bitmap via XMemCompatQueryUmaRange
//           (handles both MEM_COMMIT with Pool A/B alias resolution and MEM_RESERVE
//           with zero locks, zero syscalls, and zero SEH faults, plus a lock-free
//           bounding box fast-reject for non-placeholder addresses).
inline UmaRangeProbeResult QueryUmaRangeStateZeroExcept(uint64_t va, size_t bytes) noexcept
{
    if (va == 0ull || bytes == 0u) {
        return UmaRangeProbeResult{};
    }
    const uint64_t maxAddr = static_cast<uint64_t>((std::numeric_limits<uintptr_t>::max)());
    if (va > maxAddr || static_cast<uint64_t>(bytes) > maxAddr - va) {
        return UmaRangeProbeResult{};
    }

    const uintptr_t begin = static_cast<uintptr_t>(va);
    const uintptr_t end = begin + static_cast<uintptr_t>(bytes);

    auto* cache = uma_upload_detail::ThreadUmaIntervalCache();
    uma_upload_detail::UmaIntervalCacheEntry& entry =
        cache[uma_upload_detail::UmaIntervalCacheIndex(begin)];
    if (entry.hitsRemaining > 0u &&
        entry.readable &&
        entry.state == MEM_COMMIT &&
        begin >= entry.regionBase &&
        end <= entry.regionEnd) {
        --entry.hitsRemaining;
        return UmaRangeProbeResult{MEM_COMMIT, true, va};
    }

    const auto xmemApi = uma_upload_detail::ResolveXMemUmaApi();
    if (xmemApi.queryUmaRange) {
        UINT64 resolvedCpuVa = va;
        const DWORD xmemState =
            xmemApi.queryUmaRange(va, static_cast<SIZE_T>(bytes), &resolvedCpuVa);
        if (xmemState == MEM_COMMIT) {
            return UmaRangeProbeResult{
                MEM_COMMIT,
                true,
                resolvedCpuVa ? resolvedCpuVa : va,
            };
        }
        if (xmemState == MEM_RESERVE) {
            return UmaRangeProbeResult{MEM_RESERVE, false, va};
        }
    }

    DWORD firstState = 0u;
    bool allReadable = true;
    uintptr_t singleRegionBase = 0u;
    uintptr_t singleRegionEnd = 0u;
    size_t regionCount = 0u;

    for (uintptr_t cursor = begin; cursor < end;) {
        uma_upload_detail::UmaVirtualRegion region{};
        const bool valid = uma_upload_detail::QueryUmaVirtualRegion(cursor, region);
        if (regionCount == 0u) firstState = region.state;
        if (!valid || !region.readable) {
            allReadable = false;
            break;
        }
        if (regionCount == 0u) {
            singleRegionBase = region.begin;
            singleRegionEnd = region.end;
        }
        ++regionCount;
        cursor = region.end;
    }

    if (allReadable) {
        if (regionCount == 1u) {
            entry.regionBase = singleRegionBase;
            entry.regionEnd = singleRegionEnd;
            entry.state = MEM_COMMIT;
            entry.readable = true;
            entry.hitsRemaining = uma_upload_detail::kUmaIntervalCacheMaxHits;
        }
        return UmaRangeProbeResult{MEM_COMMIT, true, va};
    }

    return UmaRangeProbeResult{firstState, false, va};
}

inline bool FastIsUmaRangeReadableZeroExcept(
    uint64_t va, size_t bytes, uint64_t* outCpuVa = nullptr) noexcept
{
    if (va == 0ull) {
        if (outCpuVa) {
            *outCpuVa = 0ull;
        }
        return false;
    }
    if (bytes == 0u) {
        if (outCpuVa) {
            *outCpuVa = va;
        }
        return true;
    }
    const UmaRangeProbeResult probe = QueryUmaRangeStateZeroExcept(va, bytes);
    if (!probe.readable) {
        if (outCpuVa) {
            *outCpuVa = 0ull;
        }
        return false;
    }
    if (outCpuVa) {
        *outCpuVa = probe.cpuVa;
    }
    return true;
}

// Copy an already validated range; retain the SEH race guard and invalidate both aliases.
inline bool CopyProbedUmaBytes(uint64_t va, const UmaRangeProbeResult& probe, void* dst, size_t bytes) noexcept
{
    if (!dst || va == 0ull) return false;
    if (bytes == 0u) return true;
    if (!probe.readable || probe.cpuVa == 0ull) {
        return false;
    }
    if (!uma_upload_detail::CopyUmaBytesGuarded(
            reinterpret_cast<const void*>(static_cast<uintptr_t>(probe.cpuVa)),
            dst,
            static_cast<SIZE_T>(bytes))) {
        uma_upload_detail::InvalidateUmaIntervalCacheSlot(va);
        if (probe.cpuVa != va) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(probe.cpuVa);
        }
        return false;
    }
    return true;
}

// A contiguous probe cannot describe a range made of both direct and
// peer mappings. Resolve those ranges by title page, keeping each page's
// direct mapping authoritative. Preflight before writing the destination
// so a known residency hole does not produce a partial copy.
template<class Visitor>
inline bool VisitUmaReadSegments(uint64_t va, size_t bytes, Visitor&& visit) noexcept
{
    if (!va || !bytes || bytes > UINTPTR_MAX - va) return false;
    const auto full = QueryUmaRangeStateZeroExcept(va, bytes);
    if (full.readable) return visit(va, full, bytes, size_t{0});
    if (full.state != MEM_RESERVE || bytes <= 0x10000ull - (va & 0xffffull)) return false;

    const auto chunkAt = [=](size_t offset) noexcept {
        return (std::min)(bytes - offset, size_t{0x10000} - static_cast<size_t>((va + offset) & 0xffffull));
    };
    for (size_t offset = 0; offset < bytes;) {
        const size_t chunk = chunkAt(offset);
        if (!QueryUmaRangeStateZeroExcept(va + offset, chunk).readable) return false;
        offset += chunk;
    }
    for (size_t offset = 0; offset < bytes;) {
        const size_t chunk = chunkAt(offset);
        const uint64_t cur = va + offset;
        const auto page = QueryUmaRangeStateZeroExcept(cur, chunk);
        if (!page.readable || !visit(cur, page, chunk, offset)) return false;
        offset += chunk;
    }
    return true;
}

inline bool FastSafeCopyUmaBytesZeroExcept(uint64_t va, void* dst, size_t bytes) noexcept
{
    if (!dst || va == 0ull) return false;
    if (bytes == 0u) return true;
    return VisitUmaReadSegments(va, bytes, [dst](uint64_t cur, const UmaRangeProbeResult& page,
        size_t chunk, size_t offset) noexcept {
        return CopyProbedUmaBytes(cur, page, static_cast<std::byte*>(dst) + offset, chunk);
    });
}

} // namespace uma_upload

// Verify that every page in [src, src + bytes) is MEM_COMMIT and readable
// without triggering or clearing PAGE_GUARD. Requires src itself to be directly
// CPU-readable (not only via a peer alias) because callers may dereference src.
inline bool IsUmaRangeReadable(const void* src, SIZE_T bytes) noexcept
{
    if (!src) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src));
    uint64_t cpuVa = 0ull;
    return uma_upload::FastIsUmaRangeReadableZeroExcept(va, static_cast<size_t>(bytes), &cpuVa) &&
           cpuVa == va;
}

// Check page residency/protection before reading (zero-exception fast path).
// SEH handles faults only if a concurrent unmap races between validation and copy.
inline bool SafeReadUmaBytes(const void* src, void* dst, SIZE_T bytes) noexcept
{
    if (!src || !dst) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    return uma_upload::FastSafeCopyUmaBytesZeroExcept(
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src)),
        dst,
        static_cast<size_t>(bytes));
}

// Scan for non-zero bytes in UMA memory so zero-filled render
// targets and scratch buffers can short-circuit without allocating staging memory.
inline bool HasNonZeroUmaBytes(const void* src, SIZE_T bytes, bool& outHasNonZero) noexcept
{
    outHasNonZero = false;
    if (!src) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src));
    const bool ok = uma_upload::VisitUmaReadSegments(va, static_cast<size_t>(bytes),
        [&outHasNonZero](uint64_t cur, const uma_upload::UmaRangeProbeResult& page,
            size_t chunk, size_t) noexcept {
            if (!page.cpuVa) return false;
            if (outHasNonZero || uma_upload_detail::ScanUmaBytesGuarded(
                reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(page.cpuVa)), chunk, outHasNonZero)) {
                return true;
            }
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(cur);
            if (page.cpuVa != cur) uma_upload_detail::InvalidateUmaIntervalCacheSlot(page.cpuVa);
            return false;
        });
    if (!ok) outHasNonZero = false;
    return ok;
}

} // namespace pc_compat
