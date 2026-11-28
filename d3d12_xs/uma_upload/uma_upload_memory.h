#pragma once

#include <windows.h>
#include <d3d12.h>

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

inline __declspec(noinline) bool HashUmaBytesGuarded(const std::byte* src, SIZE_T bytes, UINT64& hash) noexcept
{
    constexpr UINT64 kFnvPrime = 1099511628211ull;
    __try {
        for (SIZE_T i = 0u; i < bytes; ++i) {
            hash ^= static_cast<UINT64>(static_cast<unsigned char>(src[i]));
            hash *= kFnvPrime;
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
        MEMORY_BASIC_INFORMATION mbi{};
        if (!::VirtualQuery(reinterpret_cast<const void*>(cursor), &mbi, sizeof(mbi))) {
            allReadable = false;
            if (regionCount == 0u) {
                firstState = 0u;
            }
            break;
        }
        if (regionCount == 0u) {
            firstState = mbi.State;
        }
        const bool segReadable =
            (mbi.State == MEM_COMMIT) && uma_upload_detail::IsReadableProtect(mbi.Protect);
        if (!segReadable) {
            allReadable = false;
            // Preserve firstState (the starting address's VirtualQuery State) rather than
            // overwriting MEM_COMMIT with a later segment's MEM_RESERVE.
            break;
        }
        const uintptr_t regionBegin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0u ||
            mbi.RegionSize > (std::numeric_limits<uintptr_t>::max)() - regionBegin) {
            allReadable = false;
            break;
        }
        const uintptr_t regionEnd = regionBegin + mbi.RegionSize;
        if (regionEnd <= cursor) {
            allReadable = false;
            break;
        }
        if (regionCount == 0u) {
            singleRegionBase = regionBegin;
            singleRegionEnd = regionEnd;
        }
        ++regionCount;
        cursor = regionEnd;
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

inline bool FastSafeCopyUmaBytesZeroExcept(uint64_t va, void* dst, size_t bytes) noexcept
{
    if (!dst || va == 0ull) {
        return false;
    }
    if (bytes == 0u) {
        return true;
    }
    const UmaRangeProbeResult probe = QueryUmaRangeStateZeroExcept(va, bytes);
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
    uint64_t cpuVa = 0ull;
    if (!uma_upload::FastIsUmaRangeReadableZeroExcept(va, static_cast<size_t>(bytes), &cpuVa) ||
        cpuVa == 0ull) {
        return false;
    }
    if (!uma_upload_detail::ScanUmaBytesGuarded(
            reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa)), bytes, outHasNonZero)) {
        uma_upload_detail::InvalidateUmaIntervalCacheSlot(va);
        if (cpuVa != va) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa);
        }
        outHasNonZero = false;
        return false;
    }
    return true;
}

// Fast FNV-1a 64-bit content hash for UMA memory dirty detection.
// Buffers <= 4 MiB are hashed exhaustively; larger buffers use bounded strided
// sampling (head + 256 interior 4 KiB windows + tail) for O(1) cost.
inline bool ComputeUmaContentHash(const void* src, SIZE_T bytes, UINT64& outHash) noexcept
{
    outHash = 0ull;
    if (!src) {
        return false;
    }
    constexpr UINT64 kFnvOffset = 14695981039346656037ull;
    if (bytes == 0u) {
        outHash = kFnvOffset;
        return true;
    }
    const uint64_t va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src));
    uint64_t cpuVa = 0ull;
    if (!uma_upload::FastIsUmaRangeReadableZeroExcept(va, static_cast<size_t>(bytes), &cpuVa) ||
        cpuVa == 0ull) {
        return false;
    }

    constexpr SIZE_T kFullHashThresholdBytes = 4ull * 1024ull * 1024ull;
    const auto* base = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuVa));
    UINT64 hash = kFnvOffset;

    const auto hashWindow = [&](SIZE_T windowOffset, SIZE_T windowLen) noexcept -> bool {
        if (!uma_upload_detail::HashUmaBytesGuarded(base + windowOffset, windowLen, hash)) {
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(va);
            uma_upload_detail::InvalidateUmaIntervalCacheSlot(va + static_cast<uint64_t>(windowOffset));
            if (cpuVa != va) {
                uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa);
                uma_upload_detail::InvalidateUmaIntervalCacheSlot(cpuVa + static_cast<uint64_t>(windowOffset));
            }
            return false;
        }
        return true;
    };

    if (bytes <= kFullHashThresholdBytes) {
        if (!hashWindow(0u, bytes)) {
            return false;
        }
    } else {
        constexpr SIZE_T kEdgeWindow = 16384u;
        constexpr SIZE_T kStrideWindow = 4096u;
        constexpr SIZE_T kStrideSamples = 256u;
        if (!hashWindow(0u, kEdgeWindow)) {
            return false;
        }
        const SIZE_T interiorStart = kEdgeWindow;
        const SIZE_T interiorEnd = bytes - kEdgeWindow;
        if (interiorEnd > interiorStart + kStrideWindow) {
            const SIZE_T interiorSpan = interiorEnd - interiorStart - kStrideWindow;
            for (SIZE_T i = 0u; i < kStrideSamples; ++i) {
                const SIZE_T sampleOffset = interiorStart +
                    static_cast<SIZE_T>((static_cast<UINT64>(interiorSpan) * i) / (kStrideSamples - 1u));
                if (!hashWindow(sampleOffset, kStrideWindow)) {
                    return false;
                }
            }
        } else if (interiorEnd > interiorStart) {
            if (!hashWindow(interiorStart, interiorEnd - interiorStart)) {
                return false;
            }
        }
        if (!hashWindow(bytes - kEdgeWindow, kEdgeWindow)) {
            return false;
        }
    }

    const UINT64 length64 = static_cast<UINT64>(bytes);
    if (!uma_upload_detail::HashUmaBytesGuarded(
            reinterpret_cast<const std::byte*>(&length64), sizeof(length64), hash)) {
        return false;
    }

    outHash = hash;
    return true;
}

} // namespace pc_compat
