#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include <immintrin.h>
#include <intrin.h>

namespace pc_compat {

namespace srv_backing {

inline std::atomic<uint64_t> g_tagBufCreationEpoch{1ull};

struct SharedSrwLockGuard final {
    SRWLOCK& lock;
    explicit SharedSrwLockGuard(SRWLOCK& l) noexcept : lock(l)
    {
        AcquireSRWLockShared(&lock);
    }
    ~SharedSrwLockGuard() noexcept
    {
        ReleaseSRWLockShared(&lock);
    }
    SharedSrwLockGuard(const SharedSrwLockGuard&) = delete;
    SharedSrwLockGuard& operator=(const SharedSrwLockGuard&) = delete;
};

struct ExclusiveSrwLockGuard final {
    SRWLOCK& lock;
    explicit ExclusiveSrwLockGuard(SRWLOCK& l) noexcept : lock(l)
    {
        AcquireSRWLockExclusive(&lock);
    }
    ~ExclusiveSrwLockGuard() noexcept
    {
        ReleaseSRWLockExclusive(&lock);
    }
    ExclusiveSrwLockGuard(const ExclusiveSrwLockGuard&) = delete;
    ExclusiveSrwLockGuard& operator=(const ExclusiveSrwLockGuard&) = delete;
};

template <class Key, class KeyHash, size_t kShardCount = 64u, size_t kMaxEntriesPerShard = 2048u>
struct ShardedTagLookupCache {
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line alignment padding for lock-striped shards
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        const void* owner = nullptr;
        const void* tagResource = nullptr;
        uint64_t epoch = 0ull;
        std::unordered_map<Key, uint32_t, KeyHash> map;
        std::deque<Key> order;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    std::array<Shard, kShardCount> shards;

    bool Lookup(const void* owner, const void* tagResource, uint64_t epoch,
                const Key& key, size_t keyHash, uint32_t& outId) noexcept
    {
        if (!owner || !tagResource) {
            return false;
        }
        auto& shard = shards[keyHash & (kShardCount - 1u)];
        SharedSrwLockGuard guard(shard.lock);
        if (shard.owner != owner || shard.tagResource != tagResource || shard.epoch != epoch) {
            return false;
        }
        const auto it = shard.map.find(key);
        if (it == shard.map.end()) {
            return false;
        }
        outId = it->second;
        return true;
    }

    void Insert(const void* owner, const void* tagResource, uint64_t epoch,
                const Key& key, size_t keyHash, uint32_t id) noexcept
    {
        if (!owner || !tagResource) {
            return;
        }
        auto& shard = shards[keyHash & (kShardCount - 1u)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (shard.owner != owner || shard.tagResource != tagResource || shard.epoch != epoch) {
            shard.map.clear();
            shard.order.clear();
            shard.owner = owner;
            shard.tagResource = tagResource;
            shard.epoch = epoch;
        }
        const auto it = shard.map.find(key);
        if (it != shard.map.end()) {
            it->second = id;
            return;
        }
        try {
            while (shard.map.size() >= kMaxEntriesPerShard && !shard.order.empty()) {
                shard.map.erase(shard.order.front());
                shard.order.pop_front();
            }
            const auto [insertedIt, inserted] = shard.map.emplace(key, id);
            if (inserted) {
                try {
                    shard.order.push_back(key);
                } catch (...) {
                    shard.map.erase(insertedIt);
                }
            }
        } catch (...) {
        }
    }

    void EraseIfMatch(const void* owner, const void* tagResource, uint64_t epoch,
                      const Key& key, size_t keyHash) noexcept
    {
        if (!owner || !tagResource) {
            return;
        }
        auto& shard = shards[keyHash & (kShardCount - 1u)];
        ExclusiveSrwLockGuard guard(shard.lock);
        if (shard.owner == owner && shard.tagResource == tagResource && shard.epoch == epoch) {
            shard.map.erase(key);
        }
    }
};

// 4-way unrolled 128-bit content hash for CBV deduplication.
// Returns:
//    1 : readable and matched expectedHead (if checkHead) with full hash in outLo/outHi
//    0 : readable, fast early-out because head or tail word differed (content mutated)
//   -1 : unreadable / SEH fault (E_NOINTERFACE)
// SafeHashCbv128 and SafeCopyAndHashCbv128 use identical lane mixing so hashes
// computed on copy-miss match read-only hit checks bit-for-bit with zero intermediate copy.
inline bool HasAvx2Runtime() noexcept
{
#if defined(_M_X64) || defined(__x86_64__)
    static std::atomic<int> s_hasAvx2{-1};
    const int cached = s_hasAvx2.load(std::memory_order_relaxed);
    if (cached >= 0) {
        return cached != 0;
    }
    bool detected = false;
    int cpuInfo[4]{};
    __cpuid(cpuInfo, 0);
    if (cpuInfo[0] >= 7) {
        __cpuid(cpuInfo, 1);
        const bool hasOsxsave = (cpuInfo[2] & (1 << 27)) != 0;
        const bool hasAvx = (cpuInfo[2] & (1 << 28)) != 0;
        if (hasOsxsave && hasAvx) {
            const unsigned long long xcr0 = _xgetbv(0u);
            if ((xcr0 & 0x6ull) == 0x6ull) {
                __cpuidex(cpuInfo, 7, 0);
                detected = (cpuInfo[1] & (1 << 5)) != 0;
            }
        }
    }
    s_hasAvx2.store(detected ? 1 : 0, std::memory_order_relaxed);
    return detected;
#else
    return false;
#endif
}

inline void HashLaneStep4(
    uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    a0 = std::rotl(a0 ^ w0, 27) * kP0;
    a1 = std::rotl(a1 ^ w1, 29) * kP1;
    a2 = std::rotl(a2 ^ w2, 31) * kP2;
    a3 = std::rotl(a3 ^ w3, 25) * kP3;
}

inline void InitUmaDigest128State(
    UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    a0 = 0xCBF29CE484222325ull ^ len;
    a1 = 0x9E3779B97F4A7C15ull ^ (len * kP0);
    a2 = 0xBF58476D1CE4E5B9ull ^ (len * kP1);
    a3 = 0x94D049BB133111EBull ^ (len * kP2);
}

inline void FinalizeUmaDigest128(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t& outLo, uint64_t& outHi) noexcept
{
    uint64_t h0 = a0 ^ std::rotl(a2, 35);
    uint64_t h1 = a1 ^ std::rotl(a3, 33);
    h0 ^= h0 >> 33u;
    h0 *= 0xFF51AFD7ED558CCDull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 30u;
    h1 *= 0xBF58476D1CE4E5B9ull;
    h1 ^= h1 >> 27u;
    outLo = h0 ^ (h1 >> 17u);
    outHi = h1 ^ (h0 << 13u);
}

// Compile-time policy template unifying hash-only and fused copy+hash over WC UMA ranges.
// Uses uma_upload_detail::ForEachWcStreamBlock so read-only and copy+hash paths produce
// bit-for-bit identical 128-bit digests with zero extra passes over source memory.
template <bool CopyToDst, bool DstAligned16>
inline void ProcessUmaRange128Unchecked(
    const std::byte* src, std::byte* dst, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    if constexpr (!CopyToDst) {
        (void)dst;
    }
    uma_upload_detail::ForEachWcStreamBlock(
        src,
        static_cast<SIZE_T>(len),
        [&](SIZE_T offset, auto v0, auto v1, auto v2, auto v3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            if constexpr (CopyToDst) {
                if constexpr (DstAligned16) {
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset + 32u), v2);
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset + 48u), v3);
                } else {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 32u), v2);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 48u), v3);
                }
            } else {
                (void)offset;
            }
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                static_cast<uint64_t>(_mm_extract_epi64(v1, 1)),
                a0, a1, a2, a3);
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v2)),
                static_cast<uint64_t>(_mm_extract_epi64(v2, 1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v3)),
                static_cast<uint64_t>(_mm_extract_epi64(v3, 1)),
                a0, a1, a2, a3);
#else
            (void)offset;
            (void)v0;
            (void)v1;
            (void)v2;
            (void)v3;
#endif
        },
        [&](SIZE_T offset, auto v0, auto v1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            if constexpr (CopyToDst) {
                if constexpr (DstAligned16) {
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                    _mm_store_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
                } else {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset), v0);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + offset + 16u), v1);
                }
            } else {
                (void)offset;
            }
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                static_cast<uint64_t>(_mm_extract_epi64(v1, 1)),
                a0, a1, a2, a3);
#else
            (void)offset;
            (void)v0;
            (void)v1;
#endif
        },
        [&](const std::byte* tailSrc, SIZE_T offset, SIZE_T rem) noexcept {
            std::byte* tailDst = nullptr;
            if constexpr (CopyToDst) {
                tailDst = dst + offset;
            } else {
                (void)offset;
                (void)tailDst;
            }
            SIZE_T i = 0u;
            while (rem - i >= 32u) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                std::memcpy(&w0, tailSrc + i, 8u);
                std::memcpy(&w1, tailSrc + i + 8u, 8u);
                std::memcpy(&w2, tailSrc + i + 16u, 8u);
                std::memcpy(&w3, tailSrc + i + 24u, 8u);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &w0, 8u);
                    std::memcpy(tailDst + i + 8u, &w1, 8u);
                    std::memcpy(tailDst + i + 16u, &w2, 8u);
                    std::memcpy(tailDst + i + 24u, &w3, 8u);
                }
                HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
                i += 32u;
            }
            while (rem - i >= 8u) {
                uint64_t w = 0ull;
                std::memcpy(&w, tailSrc + i, 8u);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &w, 8u);
                }
                a0 = std::rotl(a0 ^ w, 27) * kP0;
                a1 = std::rotl(a1 + w, 29) * kP1;
                i += 8u;
            }
            if (i < rem) {
                uint64_t tail = 0ull;
                const size_t tailBytes = static_cast<size_t>(rem - i);
                std::memcpy(&tail, tailSrc + i, tailBytes);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &tail, tailBytes);
                }
                a2 = std::rotl(a2 ^ tail, 31) * kP2;
                a3 = std::rotl(a3 + tail, 25) * kP3;
            }
        });
}

inline void HashUmaRangeUnchecked(
    const std::byte* p, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    ProcessUmaRange128Unchecked<false, false>(p, nullptr, len, a0, a1, a2, a3);
}

// Unified full-span or edge (8 KiB) + 64 x 256B stripe sampling scheduler for 128-bit
// UMA digests; fuses single-pass copy into dst when CopyToDst is true.
template <bool CopyToDst>
inline void SampleOrCopyUmaDigest128Unchecked(
    const std::byte* src, std::byte* dst, UINT64 len, bool fullHash,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr UINT64 kEdgeBytes = 8192ull;
    constexpr UINT64 kStripeBytes = 256ull;
    constexpr UINT64 kStripeCount = 64ull;
    if constexpr (!CopyToDst) {
        (void)dst;
    }
    if (fullHash || len <= (kEdgeBytes * 2ull + kStripeCount * kStripeBytes)) {
        ProcessUmaRange128Unchecked<CopyToDst, false>(src, dst, len, a0, a1, a2, a3);
        return;
    }
    ProcessUmaRange128Unchecked<CopyToDst, false>(src, dst, kEdgeBytes, a0, a1, a2, a3);
    UINT64 pos = kEdgeBytes;
    const UINT64 interiorStart = kEdgeBytes;
    const UINT64 interiorSpan = len - kEdgeBytes * 2ull;
    if (interiorSpan >= kStripeBytes) {
        const UINT64 step = (interiorSpan - kStripeBytes) / (kStripeCount - 1ull);
        for (UINT64 s = 0ull; s < kStripeCount; ++s) {
            const UINT64 off = interiorStart + s * step;
            if constexpr (CopyToDst) {
                if (off > pos) {
                    uma_upload_detail::StreamCopyUmaUnchecked(
                        dst + pos, src + pos, static_cast<SIZE_T>(off - pos));
                    pos = off;
                }
                if (off == pos) {
                    ProcessUmaRange128Unchecked<true, false>(
                        src + off, dst + off, kStripeBytes, a0, a1, a2, a3);
                    pos = off + kStripeBytes;
                } else {
                    ProcessUmaRange128Unchecked<false, false>(
                        src + off, nullptr, kStripeBytes, a0, a1, a2, a3);
                }
            } else {
                ProcessUmaRange128Unchecked<false, false>(
                    src + off, nullptr, kStripeBytes, a0, a1, a2, a3);
            }
        }
    }
    const UINT64 tailStart = len - kEdgeBytes;
    if constexpr (CopyToDst) {
        if (tailStart > pos) {
            uma_upload_detail::StreamCopyUmaUnchecked(
                dst + pos, src + pos, static_cast<SIZE_T>(tailStart - pos));
        }
        ProcessUmaRange128Unchecked<true, false>(
            src + tailStart, dst + tailStart, kEdgeBytes, a0, a1, a2, a3);
    } else {
        (void)pos;
        ProcessUmaRange128Unchecked<false, false>(
            src + tailStart, nullptr, kEdgeBytes, a0, a1, a2, a3);
    }
}

inline __declspec(noinline) int SafeHashCbv128(
    UINT64 address, UINT len, bool checkHead, uint64_t expectedHead,
    uint32_t expectedTailLo,
    uint64_t& outLo, uint64_t& outHi) noexcept
{
    if (address == 0ull || len == 0u) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (static_cast<UINT64>(len - 1u) > maxAddress - address) {
        return -1;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(static_cast<UINT64>(len), a0, a1, a2, a3);
    __try {
        if (checkHead) {
            if (len >= 8u) {
                uint64_t firstWord = 0ull;
                std::memcpy(&firstWord, src, 8u);
                if (firstWord != expectedHead) {
                    return 0;
                }
            }
            if (len >= 12u) {
                uint32_t lastDword = 0u;
                std::memcpy(&lastDword, src + (len - 4u), 4u);
                if (lastDword != expectedTailLo) {
                    return 0;
                }
            }
        }
        HashUmaRangeUnchecked(src, static_cast<UINT64>(len), a0, a1, a2, a3);
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return -1;
    }
    FinalizeUmaDigest128(a0, a1, a2, a3, outLo, outHi);
    return 1;
}

// Internal pure-AVX2 / pure-SSE2 zero-stall copy+hash+tail-zero body (caller provides __try).
inline void CopyHashZeroCbvUnchecked(
    const std::byte* src, std::byte* dst, UINT len, UINT alignedLen,
    bool useAvx2, bool dstAligned16,
    uint64_t& outLo, uint64_t& outHi, uint64_t& outHeadWord, uint32_t& outTailLo) noexcept
{
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(static_cast<UINT64>(len), a0, a1, a2, a3);
    uint64_t capturedHead = 0ull;
    uint32_t capturedTailLo = 0u;

    if (len >= 8u) {
        std::memcpy(&capturedHead, src, 8u);
    }
    if (len >= 12u) {
        std::memcpy(&capturedTailLo, src + (len - 4u), 4u);
    }

    if (dstAligned16) {
        ProcessUmaRange128Unchecked<true, true>(src, dst, static_cast<UINT64>(len), a0, a1, a2, a3);
    } else {
        ProcessUmaRange128Unchecked<true, false>(src, dst, static_cast<UINT64>(len), a0, a1, a2, a3);
    }
    if (alignedLen > len) {
        UINT z = len;
#if defined(_M_X64) || defined(__x86_64__)
        if (useAvx2) {
            const UINT headEnd = (std::min)(alignedLen, (z + 31u) & ~31u);
            const uint64_t zero64 = 0ull;
            while (z + 8u <= headEnd) {
                std::memcpy(dst + z, &zero64, 8u);
                z += 8u;
            }
            while (z < headEnd) {
                dst[z++] = std::byte{0};
            }
            const __m256i z256 = _mm256_setzero_si256();
            while (z + 32u <= alignedLen) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(dst + z), z256);
                z += 32u;
            }
        } else {
            const UINT headEnd = (std::min)(alignedLen, (z + 15u) & ~15u);
            const uint64_t zero64 = 0ull;
            while (z + 8u <= headEnd) {
                std::memcpy(dst + z, &zero64, 8u);
                z += 8u;
            }
            while (z < headEnd) {
                dst[z++] = std::byte{0};
            }
            const __m128i z128 = _mm_setzero_si128();
            while (z + 16u <= alignedLen) {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + z), z128);
                z += 16u;
            }
        }
#else
        (void)useAvx2;
#endif
        while (z < alignedLen) {
            dst[z++] = std::byte{0};
        }
    }
    FinalizeUmaDigest128(a0, a1, a2, a3, outLo, outHi);
    outHeadWord = capturedHead;
    outTailLo = capturedTailLo;
}

// Single-pass SEH-guarded SIMD copy from title UMA directly into 256B-aligned
// write-combined upload ring with 64B WC bursts, fused 4-way 128-bit hash, and
// contiguous SIMD tail zero-padding.
inline __declspec(noinline) bool SafeCopyAndHashCbv128(
    UINT64 address, std::byte* dst, UINT len, UINT alignedLen,
    uint64_t& outLo, uint64_t& outHi, uint64_t& outHeadWord, uint32_t& outTailLo) noexcept
{
    outHeadWord = 0ull;
    outTailLo = 0u;
    if (address == 0ull || !dst || len == 0u || alignedLen < len) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (static_cast<UINT64>(len - 1u) > maxAddress - address) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    const bool useAvx2 = HasAvx2Runtime() && ((reinterpret_cast<uintptr_t>(dst) & 31u) == 0u);
    const bool dstAligned16 = ((reinterpret_cast<uintptr_t>(dst) & 15u) == 0u);
    bool ok = false;
    __try {
        CopyHashZeroCbvUnchecked(
            src, dst, len, alignedLen, useAvx2, dstAligned16,
            outLo, outHi, outHeadWord, outTailLo);
        ok = true;
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        ok = false;
    }
#if defined(_M_X64) || defined(__x86_64__)
    if (useAvx2) {
        _mm256_zeroupper();
    }
#endif
    return ok;
}

struct CbvVerifyExpect {
    uint64_t hashLo = 0ull;
    uint64_t hashHi = 0ull;
    uint64_t headWord = 0ull;
    uint32_t tailWordLo = 0u;
    UINT len = 0u;
    UINT alignedLen = 0u;
};

struct CbvHashResult {
    uint64_t hashLo = 0ull;
    uint64_t hashHi = 0ull;
    uint64_t headWord = 0ull;
    uint32_t tailWordLo = 0u;
};

// Single-SEH-frame fused memo-verify-or-copy helper:
//   Returns  1: content unchanged (head, tail, and 128-bit hash matched; dst untouched).
//   Returns  0: content mutated; copied into dst + zero-padded to alignedLen with new hash/head/tail.
//   Returns -1: unreadable / SEH fault (E_NOINTERFACE).
inline __declspec(noinline) int SafeTryVerifyOrCopyCbv128(
    UINT64 address, std::byte* dst,
    const CbvVerifyExpect& expect,
    CbvHashResult& outRes) noexcept
{
    const UINT len = expect.len;
    const UINT alignedLen = expect.alignedLen;
    if (address == 0ull || !dst || len == 0u || alignedLen < len) {
        return -1;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (static_cast<UINT64>(len - 1u) > maxAddress - address) {
        return -1;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    bool avxUsed = false;
    int result = -1;
    __try {
        bool maybeMatch = true;
        if (len >= 8u) {
            uint64_t firstWord = 0ull;
            std::memcpy(&firstWord, src, 8u);
            if (firstWord != expect.headWord) {
                maybeMatch = false;
            }
            if (maybeMatch && len >= 12u) {
                uint32_t lastDword = 0u;
                std::memcpy(&lastDword, src + (len - 4u), 4u);
                if (lastDword != expect.tailWordLo) {
                    maybeMatch = false;
                }
            }
        }
        if (maybeMatch) {
            uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
            InitUmaDigest128State(static_cast<UINT64>(len), a0, a1, a2, a3);
            HashUmaRangeUnchecked(src, static_cast<UINT64>(len), a0, a1, a2, a3);
            uint64_t checkLo = 0ull;
            uint64_t checkHi = 0ull;
            FinalizeUmaDigest128(a0, a1, a2, a3, checkLo, checkHi);
            if (checkLo == expect.hashLo && checkHi == expect.hashHi) {
                result = 1;
            }
        }
        if (result != 1) {
            const bool useAvx2 = HasAvx2Runtime() && ((reinterpret_cast<uintptr_t>(dst) & 31u) == 0u);
            const bool dstAligned16 = ((reinterpret_cast<uintptr_t>(dst) & 15u) == 0u);
            avxUsed = useAvx2;
            CopyHashZeroCbvUnchecked(
                src, dst, len, alignedLen, useAvx2, dstAligned16,
                outRes.hashLo, outRes.hashHi, outRes.headWord, outRes.tailWordLo);
            result = 0;
        }
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        result = -1;
    }
#if defined(_M_X64) || defined(__x86_64__)
    if (avxUsed) {
        _mm256_zeroupper();
    }
#endif
    return result;
}

// Fast SEH-guarded 128-bit content digest for UMA upload buffers and UMA textures.
// When fullHash is true, hashes every byte in [address, address + copyBytes); otherwise
// hashes head (8 KiB), tail (8 KiB), and 64 evenly spaced 256-byte stripes across the span.
inline __declspec(noinline) bool SafeHashUmaBytes128(
    UINT64 address, UINT64 copyBytes, bool fullHash,
    uint64_t& outLo, uint64_t& outHi, std::byte* copyDst = nullptr) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    if (address == 0ull || copyBytes == 0ull) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (copyBytes - 1ull > maxAddress - address) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    uint64_t a0 = 0ull, a1 = 0ull, a2 = 0ull, a3 = 0ull;
    InitUmaDigest128State(copyBytes, a0, a1, a2, a3);

    __try {
        if (copyDst) {
            SampleOrCopyUmaDigest128Unchecked<true>(src, copyDst, copyBytes, fullHash, a0, a1, a2, a3);
        } else {
            SampleOrCopyUmaDigest128Unchecked<false>(src, nullptr, copyBytes, fullHash, a0, a1, a2, a3);
        }
    } __except (uma_upload_detail::FilterUmaAccessException(GetExceptionCode())) {
        return false;
    }

    FinalizeUmaDigest128(a0, a1, a2, a3, outLo, outHi);
    return true;
}

inline ULONG ProbeUploadComRefCount(ID3D12Resource* res) noexcept
{
    if (!res) {
        return 0u;
    }
    res->AddRef();
    return res->Release();
}

inline UINT64 RoundUploadRecycleBucketBytes(UINT64 allocBytes) noexcept
{
    constexpr UINT64 kMinBucketBytes = 64ull * 1024ull;
    constexpr UINT64 kMaxBucketBytes = 32ull * 1024ull * 1024ull;
    if (allocBytes < kMinBucketBytes) {
        return allocBytes;
    }
    if (allocBytes >= kMaxBucketBytes) {
        return kMaxBucketBytes;
    }
    if (allocBytes <= 1024ull * 1024ull) {
        UINT64 b = kMinBucketBytes;
        while (b < allocBytes) {
            b <<= 1u;
        }
        return b;
    }
    if (allocBytes <= 4ull * 1024ull * 1024ull) {
        constexpr UINT64 kStep = 512ull * 1024ull;
        return ((allocBytes + kStep - 1ull) / kStep) * kStep;
    }
    if (allocBytes <= 16ull * 1024ull * 1024ull) {
        constexpr UINT64 kStep = 2ull * 1024ull * 1024ull;
        return ((allocBytes + kStep - 1ull) / kStep) * kStep;
    }
    constexpr UINT64 kStep = 4ull * 1024ull * 1024ull;
    return (std::min)(kMaxBucketBytes, ((allocBytes + kStep - 1ull) / kStep) * kStep);
}

// Bounded, persistently-mapped, size-bucketed recycle pool for large (>= 64 KiB)
// UMA UPLOAD buffers evicted from GetOrCreateUploadBuffer.
// Only recycles buffers whose COM refcount == 1 (zero in-flight GPU keepAlive,
// zero descriptor mirror records, zero active callers) after eviction callbacks ran.
class UmaUploadRecyclePool final {
public:
    static constexpr UINT64 kMinRecycleBytes = 64ull * 1024ull;
    static constexpr UINT64 kMaxRecycleBytes = 32ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPooledBytes = 64ull * 1024ull * 1024ull;
    static constexpr size_t kMaxPooledCount = 48u;

    static UmaUploadRecyclePool& Instance() noexcept
    {
        static auto* s_instance = new UmaUploadRecyclePool();
        return *s_instance;
    }

    bool Acquire(const void* ownerResolver,
                 ID3D12Device* device,
                 UINT64 ownerEpoch,
                 UINT64 bucketBytes,
                 Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                 std::byte*& outMapped) noexcept
    {
        outRes.Reset();
        outMapped = nullptr;
        if (!ownerResolver || !device || bucketBytes < kMinRecycleBytes || bucketBytes > kMaxRecycleBytes) {
            return false;
        }
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toDestroy;
        bool hit = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            EnsureOwnerLocked(ownerResolver, device, ownerEpoch, toDestroy);
            const auto bit = buckets_.find(bucketBytes);
            if (bit != buckets_.end() && !bit->second.empty()) {
                const auto lruIt = bit->second.back();
                bit->second.pop_back();
                if (bit->second.empty()) {
                    buckets_.erase(bit);
                }
                outRes = std::move(lruIt->resource);
                outMapped = lruIt->mapped;
                const UINT64 bytes = lruIt->capacityBytes;
                lru_.erase(lruIt);
                pooledBytes_ = (pooledBytes_ >= bytes) ? (pooledBytes_ - bytes) : 0ull;
                if (pooledCount_ > 0u) {
                    --pooledCount_;
                }
                hit = (outRes != nullptr && outMapped != nullptr);
            }
        }
        toDestroy.clear();
        return hit;
    }

    void RegisterMapped(const void* ownerResolver,
                        ID3D12Device* device,
                        UINT64 ownerEpoch,
                        ID3D12Resource* res,
                        std::byte* mapped,
                        UINT64 capacityBytes) noexcept
    {
        if (!ownerResolver || !device || !res || !mapped ||
            capacityBytes < kMinRecycleBytes || capacityBytes > kMaxRecycleBytes) {
            return;
        }
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toDestroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            EnsureOwnerLocked(ownerResolver, device, ownerEpoch, toDestroy);
            try {
                mappedRegistry_[res] = MappedMeta{mapped, capacityBytes};
            } catch (...) {
            }
        }
        toDestroy.clear();
    }

    bool TryRecycleOrForget(const void* ownerResolver,
                            ID3D12Device* device,
                            UINT64 ownerEpoch,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& inOutRes) noexcept
    {
        if (!inOutRes) {
            return false;
        }
        ID3D12Resource* const raw = inOutRes.Get();
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toDestroy;
        bool recycled = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ownerResolver_ != ownerResolver || ownerDevice_ != device || ownerEpoch_ != ownerEpoch) {
                mappedRegistry_.erase(raw);
                return false;
            }
            const auto mit = mappedRegistry_.find(raw);
            if (mit == mappedRegistry_.end()) {
                return false;
            }
            const MappedMeta meta = mit->second;
            if (!meta.mapped || meta.capacityBytes < kMinRecycleBytes ||
                meta.capacityBytes > kMaxRecycleBytes || meta.capacityBytes > kMaxPooledBytes ||
                ProbeUploadComRefCount(raw) != 1u) {
                mappedRegistry_.erase(mit);
                return false;
            }
            try {
                while (!lru_.empty() &&
                       (pooledBytes_ + meta.capacityBytes > kMaxPooledBytes ||
                        pooledCount_ >= kMaxPooledCount)) {
                    EvictOldestLocked(toDestroy);
                }
                lru_.push_front(PooledEntry{std::move(inOutRes), meta.mapped, meta.capacityBytes});
                try {
                    buckets_[meta.capacityBytes].push_back(lru_.begin());
                    pooledBytes_ += meta.capacityBytes;
                    ++pooledCount_;
                    recycled = true;
                } catch (...) {
                    inOutRes = std::move(lru_.front().resource);
                    lru_.pop_front();
                    mappedRegistry_.erase(raw);
                }
            } catch (...) {
                mappedRegistry_.erase(raw);
            }
        }
        toDestroy.clear();
        return recycled;
    }

    void ForgetDropped(const std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped) noexcept
    {
        if (dropped.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& r : dropped) {
            if (r) {
                mappedRegistry_.erase(r.Get());
            }
        }
    }

    void TrimTo(const void* ownerResolver, UINT64 targetBytes) noexcept
    {
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> toDestroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ownerResolver_ != ownerResolver) {
                return;
            }
            while (!lru_.empty() && pooledBytes_ > targetBytes) {
                EvictOldestLocked(toDestroy);
            }
        }
        toDestroy.clear();
    }

private:
    struct MappedMeta {
        std::byte* mapped = nullptr;
        UINT64 capacityBytes = 0ull;
    };

    struct PooledEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        UINT64 capacityBytes = 0ull;
    };

    void EnsureOwnerLocked(const void* ownerResolver,
                           ID3D12Device* device,
                           UINT64 ownerEpoch,
                           std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& toDestroy) noexcept
    {
        if (ownerResolver_ == ownerResolver && ownerDevice_ == device && ownerEpoch_ == ownerEpoch) {
            return;
        }
        for (auto& e : lru_) {
            if (e.resource) {
                try {
                    toDestroy.push_back(std::move(e.resource));
                } catch (...) {
                }
            }
        }
        lru_.clear();
        buckets_.clear();
        mappedRegistry_.clear();
        pooledBytes_ = 0ull;
        pooledCount_ = 0u;
        ownerResolver_ = ownerResolver;
        ownerDevice_ = device;
        ownerEpoch_ = ownerEpoch;
    }

    void EvictOldestLocked(std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& toDestroy) noexcept
    {
        if (lru_.empty()) {
            return;
        }
        auto victimIt = lru_.end();
        --victimIt;
        const UINT64 bytes = victimIt->capacityBytes;
        ID3D12Resource* const raw = victimIt->resource.Get();
        const auto bit = buckets_.find(bytes);
        if (bit != buckets_.end()) {
            auto& vec = bit->second;
            for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
                if (*vit == victimIt) {
                    vec.erase(vit);
                    break;
                }
            }
            if (vec.empty()) {
                buckets_.erase(bit);
            }
        }
        if (raw) {
            mappedRegistry_.erase(raw);
        }
        if (victimIt->resource) {
            try {
                toDestroy.push_back(std::move(victimIt->resource));
            } catch (...) {
            }
        }
        lru_.erase(victimIt);
        pooledBytes_ = (pooledBytes_ >= bytes) ? (pooledBytes_ - bytes) : 0ull;
        if (pooledCount_ > 0u) {
            --pooledCount_;
        }
    }

    std::mutex mutex_;
    const void* ownerResolver_ = nullptr;
    ID3D12Device* ownerDevice_ = nullptr;
    UINT64 ownerEpoch_ = 0ull;
    std::list<PooledEntry> lru_;
    std::unordered_map<UINT64, std::vector<std::list<PooledEntry>::iterator>> buckets_;
    std::unordered_map<ID3D12Resource*, MappedMeta> mappedRegistry_;
    UINT64 pooledBytes_ = 0ull;
    size_t pooledCount_ = 0u;
};

inline void CopyUmaBytesWithPageFallback(
    UINT64 srcAddr, std::byte* dstBytes, UINT64 copyBytes, UINT64 totalPadBytes) noexcept
{
    if (!dstBytes) {
        return;
    }
    if (SafeSehReadAddress(srcAddr, dstBytes, static_cast<size_t>(copyBytes))) {
        if (totalPadBytes > copyBytes) {
            std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(totalPadBytes - copyBytes));
        }
        return;
    }
    UINT64 copied = 0ull;
    constexpr UINT64 kPageChunk = 4096ull;
    while (copied < copyBytes) {
        const UINT64 curAddr = srcAddr + copied;
        const UINT64 toPageEnd = kPageChunk - (curAddr & (kPageChunk - 1ull));
        const UINT64 chunk = (std::min)(copyBytes - copied, toPageEnd);
        if (!SafeSehReadAddress(curAddr, dstBytes + copied, static_cast<size_t>(chunk))) {
            break;
        }
        copied += chunk;
    }
    if (copied < totalPadBytes) {
        std::memset(dstBytes + copied, 0, static_cast<size_t>(totalPadBytes - copied));
    }
}

} // namespace srv_backing

} // namespace pc_compat
#endif
