#pragma once

#include <windows.h>
#include <d3d12.h>

#include "../memory/scarlett_mapped_identity.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#include <intrin.h>
#endif

namespace pc_compat {

inline constexpr UINT64 kMaxSingleUploadBytes = 64ull * 1024ull * 1024ull;

// Resolve Xbox dual-mapped virtual alias pools (e.g. GPU Pool B -> mapped CPU Pool A) via xmem.dll.
inline UINT64 TranslateScarlettUmaAlias(UINT64 titleAddress) noexcept
{
    return mapped_identity::TranslateAlias(titleAddress);
}

namespace uma_upload_detail {

inline bool IsReadableProtect(DWORD protect) noexcept
{
    return mapped_identity::IsProtectionReadable(protect);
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

inline bool HasSse41StreamingLoad() noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    static std::atomic<int> s_hasSse41{-1};
    const int cached = s_hasSse41.load(std::memory_order_relaxed);
    if (cached >= 0) {
        return cached != 0;
    }
    int cpuInfo[4]{};
    __cpuid(cpuInfo, 1);
    const bool supported = (cpuInfo[2] & (1 << 19)) != 0;
    s_hasSse41.store(supported ? 1 : 0, std::memory_order_relaxed);
    return supported;
#else
    return false;
#endif
}

// Streaming non-temporal load copy for potentially PAGE_WRITECOMBINE UMA memory.
// Uses 64-byte cache-line-aligned MOVNTDQA bursts on x64 SSE4.1 so reads from WC
// pages utilize hardware line-fill buffers instead of serialized uncached loads,
// with negligible overhead on normal write-back RAM.
inline void StreamCopyUmaUnchecked(void* dst, const void* src, SIZE_T bytes) noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    if (bytes >= 64u && HasSse41StreamingLoad()) {
        auto* d = static_cast<std::byte*>(dst);
        const auto* s = static_cast<const std::byte*>(src);
        const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(s);
        const SIZE_T head16 = (16u - (srcAddr & 15u)) & 15u;
        if (head16 != 0u) {
            std::memcpy(d, s, head16);
            d += head16;
            s += head16;
            bytes -= head16;
        }
        if (bytes >= 128u) {
            while ((reinterpret_cast<uintptr_t>(s) & 63u) != 0u && bytes >= 16u) {
                const __m128i v = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s)));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d), v);
                s += 16u;
                d += 16u;
                bytes -= 16u;
            }
        }
        while (bytes >= 64u) {
            const __m128i v0 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s)));
            const __m128i v1 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s + 16u)));
            const __m128i v2 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s + 32u)));
            const __m128i v3 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s + 48u)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 16u), v1);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 32u), v2);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + 48u), v3);
            s += 64u;
            d += 64u;
            bytes -= 64u;
        }
        while (bytes >= 16u) {
            const __m128i v = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(s)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), v);
            s += 16u;
            d += 16u;
            bytes -= 16u;
        }
        if (bytes != 0u) {
            std::memcpy(d, s, bytes);
        }
        return;
    }
#endif
    std::memcpy(dst, src, bytes);
}

// Streams WC-friendly 64B/32B SIMD blocks over [src, src + bytes) with zero intermediate
// heap allocation and no virtual dispatch:
// - x64 SSE4.1 + 16B-aligned src: direct 4x/2x MOVNTDQA into on64 / on32.
// - x64 SSE4.1 + unaligned src: 512B stack staging via StreamCopyUmaUnchecked, then
//   aligned _mm_load_si128 into on64 / on32.
// - Remaining tail (< 32B) or non-SSE4.1 / small (< 64B) spans: forwarded to onTail.
template <class OnVec64, class OnVec32, class OnScalarTail>
__forceinline void ForEachWcStreamBlock(
    const std::byte* src,
    SIZE_T bytes,
    OnVec64&& on64,
    OnVec32&& on32,
    OnScalarTail&& onTail) noexcept
{
    SIZE_T off = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    if (bytes >= 64u && HasSse41StreamingLoad()) {
        if ((reinterpret_cast<uintptr_t>(src) & 15u) == 0u) {
            while (bytes - off >= 64u) {
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off + 16u)));
                const __m128i v2 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off + 32u)));
                const __m128i v3 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off + 48u)));
                on64(off, v0, v1, v2, v3);
                off += 64u;
            }
            if (bytes - off >= 32u) {
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + off + 16u)));
                on32(off, v0, v1);
                off += 32u;
            }
        } else {
            alignas(64) std::byte chunk[512];
            while (bytes - off >= 32u) {
                const SIZE_T chunkBytes =
                    (std::min)(static_cast<SIZE_T>(sizeof(chunk)), (bytes - off) & ~SIZE_T{31u});
                StreamCopyUmaUnchecked(chunk, src + off, chunkBytes);
                SIZE_T c = 0u;
                while (chunkBytes - c >= 64u) {
                    const __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c));
                    const __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c + 16u));
                    const __m128i v2 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c + 32u));
                    const __m128i v3 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c + 48u));
                    on64(off + c, v0, v1, v2, v3);
                    c += 64u;
                }
                if (chunkBytes - c >= 32u) {
                    const __m128i v0 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c));
                    const __m128i v1 = _mm_load_si128(reinterpret_cast<const __m128i*>(chunk + c + 16u));
                    on32(off + c, v0, v1);
                    c += 32u;
                }
                off += chunkBytes;
            }
        }
    }
#else
    (void)on64;
    (void)on32;
#endif
    if (off < bytes) {
        onTail(src + off, off, bytes - off);
    }
}

// Finds the exact non-zero byte span [outFirst, outLastEnd) inside [src, src + bytes).
// Sets outFirst = outLastEnd = 0 when the entire buffer is zero.
// Both forward and backward probes use 64B MOVNTDQA bursts + _mm_testz_si128 on x64 SSE4.1.
inline void StreamFindNonZeroSpanUmaUnchecked(
    const std::byte* src,
    SIZE_T bytes,
    SIZE_T& outFirst,
    SIZE_T& outLastEnd) noexcept
{
    outFirst = 0u;
    outLastEnd = 0u;
    if (!src || bytes == 0u) {
        return;
    }

    SIZE_T first = bytes;
    SIZE_T offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    const bool useStream = (bytes >= 64u && HasSse41StreamingLoad());
    if (useStream) {
        const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
        const SIZE_T head16 = (16u - (srcAddr & 15u)) & 15u;
        for (; offset < head16; ++offset) {
            if (src[offset] != std::byte{0}) {
                first = offset;
                break;
            }
        }
        if (first == bytes) {
            const auto findFirstInVec = [](const __m128i v, SIZE_T baseOff) noexcept -> SIZE_T {
                const int zeroMask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_setzero_si128()));
                const unsigned long nonZeroMask = static_cast<unsigned long>(~zeroMask) & 0xFFFFul;
                unsigned long bit = 0ul;
                if (_BitScanForward(&bit, nonZeroMask)) {
                    return baseOff + static_cast<SIZE_T>(bit);
                }
                return baseOff;
            };
            for (; bytes - offset >= 64u; offset += 64u) {
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 16u)));
                const __m128i v2 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 32u)));
                const __m128i v3 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 48u)));
                const __m128i comb = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
                if (!_mm_testz_si128(comb, comb)) {
                    if (!_mm_testz_si128(v0, v0)) {
                        first = findFirstInVec(v0, offset);
                    } else if (!_mm_testz_si128(v1, v1)) {
                        first = findFirstInVec(v1, offset + 16u);
                    } else if (!_mm_testz_si128(v2, v2)) {
                        first = findFirstInVec(v2, offset + 32u);
                    } else {
                        first = findFirstInVec(v3, offset + 48u);
                    }
                    break;
                }
            }
            if (first == bytes) {
                for (; bytes - offset >= 16u; offset += 16u) {
                    const __m128i v = _mm_stream_load_si128(
                        reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset)));
                    if (!_mm_testz_si128(v, v)) {
                        first = findFirstInVec(v, offset);
                        break;
                    }
                }
            }
        }
    }
#endif
    if (first == bytes) {
        for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
            UINT64 word = 0ull;
            std::memcpy(&word, src + offset, sizeof(word));
            if (word != 0ull) {
                for (SIZE_T b = 0u; b < sizeof(UINT64); ++b) {
                    if (src[offset + b] != std::byte{0}) {
                        first = offset + b;
                        break;
                    }
                }
                break;
            }
        }
    }
    if (first == bytes) {
        for (; offset < bytes; ++offset) {
            if (src[offset] != std::byte{0}) {
                first = offset;
                break;
            }
        }
    }
    if (first == bytes) {
        return;
    }

    SIZE_T lastEnd = first + 1u;
    SIZE_T tail = bytes;
    bool foundLast = false;
#if defined(_M_X64) || defined(__x86_64__)
    if (useStream && tail - first >= 64u) {
        const auto findLastEndInVec = [](const __m128i v, SIZE_T baseOff) noexcept -> SIZE_T {
            const int zeroMask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_setzero_si128()));
            const unsigned long nonZeroMask = static_cast<unsigned long>(~zeroMask) & 0xFFFFul;
            unsigned long bit = 0ul;
            if (_BitScanReverse(&bit, nonZeroMask)) {
                return baseOff + static_cast<SIZE_T>(bit) + 1u;
            }
            return baseOff + 16u;
        };
        const SIZE_T tailMisalign = static_cast<SIZE_T>(reinterpret_cast<uintptr_t>(src + tail) & 15u);
        const SIZE_T tailScalar = (std::min)(tailMisalign, tail - first);
        for (SIZE_T k = 0u; k < tailScalar; ++k) {
            if (src[tail - 1u] != std::byte{0}) {
                lastEnd = tail;
                foundLast = true;
                break;
            }
            --tail;
        }
        if (!foundLast) {
            while (tail - first >= 64u) {
                const SIZE_T blockBase = tail - 64u;
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + blockBase)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + blockBase + 16u)));
                const __m128i v2 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + blockBase + 32u)));
                const __m128i v3 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + blockBase + 48u)));
                const __m128i comb = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
                if (!_mm_testz_si128(comb, comb)) {
                    if (!_mm_testz_si128(v3, v3)) {
                        lastEnd = findLastEndInVec(v3, blockBase + 48u);
                    } else if (!_mm_testz_si128(v2, v2)) {
                        lastEnd = findLastEndInVec(v2, blockBase + 32u);
                    } else if (!_mm_testz_si128(v1, v1)) {
                        lastEnd = findLastEndInVec(v1, blockBase + 16u);
                    } else {
                        lastEnd = findLastEndInVec(v0, blockBase);
                    }
                    foundLast = true;
                    break;
                }
                tail = blockBase;
            }
        }
        if (!foundLast) {
            while (tail - first >= 16u) {
                const SIZE_T blockBase = tail - 16u;
                const __m128i v = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + blockBase)));
                if (!_mm_testz_si128(v, v)) {
                    lastEnd = findLastEndInVec(v, blockBase);
                    foundLast = true;
                    break;
                }
                tail = blockBase;
            }
        }
    }
#endif
    if (!foundLast) {
        while (tail - first >= sizeof(UINT64)) {
            UINT64 word = 0ull;
            std::memcpy(&word, src + tail - sizeof(UINT64), sizeof(word));
            if (word != 0ull) {
                for (SIZE_T k = 0u; k < sizeof(UINT64); ++k) {
                    if (src[tail - 1u - k] != std::byte{0}) {
                        lastEnd = tail - k;
                        foundLast = true;
                        break;
                    }
                }
                break;
            }
            tail -= sizeof(UINT64);
        }
    }
    if (!foundLast) {
        while (tail > first) {
            if (src[tail - 1u] != std::byte{0}) {
                lastEnd = tail;
                break;
            }
            --tail;
        }
    }
    outFirst = first;
    outLastEnd = lastEnd;
}

inline void StreamScanNonZeroUmaUnchecked(const std::byte* src, SIZE_T bytes, bool& outHasNonZero) noexcept
{
    SIZE_T offset = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    if (bytes >= 64u && HasSse41StreamingLoad()) {
        const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
        const SIZE_T head16 = (16u - (srcAddr & 15u)) & 15u;
        for (; offset < head16; ++offset) {
            if (src[offset] != std::byte{0}) {
                outHasNonZero = true;
                return;
            }
        }
        for (; bytes - offset >= 64u; offset += 64u) {
            const __m128i v0 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset)));
            const __m128i v1 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 16u)));
            const __m128i v2 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 32u)));
            const __m128i v3 = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset + 48u)));
            const __m128i comb = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
            if (!_mm_testz_si128(comb, comb)) {
                outHasNonZero = true;
                return;
            }
        }
        for (; bytes - offset >= 16u; offset += 16u) {
            const __m128i v = _mm_stream_load_si128(reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + offset)));
            if (!_mm_testz_si128(v, v)) {
                outHasNonZero = true;
                return;
            }
        }
    }
#endif
    for (; bytes - offset >= sizeof(UINT64); offset += sizeof(UINT64)) {
        UINT64 word = 0ull;
        std::memcpy(&word, src + offset, sizeof(word));
        if (word != 0ull) {
            outHasNonZero = true;
            return;
        }
    }
    for (; offset < bytes; ++offset) {
        if (src[offset] != std::byte{0}) {
            outHasNonZero = true;
            return;
        }
    }
}

inline __declspec(noinline) bool CopyUmaBytesGuarded(const void* src, void* dst, SIZE_T bytes) noexcept
{
    __try {
        StreamCopyUmaUnchecked(dst, src, bytes);
        return true;
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }
}

inline __declspec(noinline) bool ScanUmaBytesGuarded(const std::byte* src, SIZE_T bytes, bool& outHasNonZero) noexcept
{
    __try {
        StreamScanNonZeroUmaUnchecked(src, bytes, outHasNonZero);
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
    return XMemUmaApi{mapped_identity::Resolve().queryUmaRange};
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
