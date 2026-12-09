#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include <immintrin.h>
#include <intrin.h>

#include "../memory/scarlett_resource_pool_core.h"

namespace pc_compat {

namespace srv_backing {

inline std::atomic<uint64_t> g_tagBufCreationEpoch{1ull};

// Test-only one-shot Signal failure injection for the neutral-gray upload
// submit paths in srv_backing_upload.cpp (UploadLocked and
// CopyOverlappingMipsLocked). nthSignal is 1-based over submit-path Signals
// after arming; 0 disarms. The armed call returns failureHr without issuing
// the real Signal. All other submit Signals and the reset drain re-Signal
// stay real.
void ArmSrvBackingSignalFailureForTest(UINT64 nthSignal, HRESULT failureHr) noexcept;

using SharedSrwLockGuard = pc_compat::SrwSharedGuard;
using ExclusiveSrwLockGuard = pc_compat::SrwExclusiveGuard;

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

inline constexpr uint64_t kUmaDigestP0 = 0x9E3779B185EBCA87ull;
inline constexpr uint64_t kUmaDigestP1 = 0xC2B2AE3D27D4EB4Full;
inline constexpr uint64_t kUmaDigestP2 = 0x165667B19E3779F9ull;
inline constexpr uint64_t kUmaDigestP3 = 0x85EBCA77C2B2AE63ull;

inline bool IsValidUmaByteRange(UINT64 address, UINT64 len) noexcept
{
    if (address == 0ull || len == 0ull) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    return (len - 1ull) <= (maxAddress - address);
}

inline void HashLaneStep4(
    uint64_t w0, uint64_t w1, uint64_t w2, uint64_t w3,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    a0 = std::rotl(a0 ^ w0, 27) * kUmaDigestP0;
    a1 = std::rotl(a1 ^ w1, 29) * kUmaDigestP1;
    a2 = std::rotl(a2 ^ w2, 31) * kUmaDigestP2;
    a3 = std::rotl(a3 ^ w3, 25) * kUmaDigestP3;
}

inline void InitUmaDigest128State(
    UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    a0 = 0xCBF29CE484222325ull ^ len;
    a1 = 0x9E3779B97F4A7C15ull ^ (len * kUmaDigestP0);
    a2 = 0xBF58476D1CE4E5B9ull ^ (len * kUmaDigestP1);
    a3 = 0x94D049BB133111EBull ^ (len * kUmaDigestP2);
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
    if constexpr (!CopyToDst) {
        (void)dst;
    }
#if defined(_M_X64) || defined(__x86_64__)
    const auto storeVec = [&](SIZE_T off, __m128i v) noexcept {
        if constexpr (CopyToDst) {
            if constexpr (DstAligned16) {
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + off), v);
            } else {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off), v);
            }
        } else {
            (void)off;
            (void)v;
        }
    };
    const auto hashVec2 = [&](__m128i va, __m128i vb) noexcept {
        HashLaneStep4(
            static_cast<uint64_t>(_mm_cvtsi128_si64(va)),
            static_cast<uint64_t>(_mm_extract_epi64(va, 1)),
            static_cast<uint64_t>(_mm_cvtsi128_si64(vb)),
            static_cast<uint64_t>(_mm_extract_epi64(vb, 1)),
            a0, a1, a2, a3);
    };
#endif
    uma_upload_detail::ForEachWcStreamBlock(
        src,
        static_cast<SIZE_T>(len),
        [&](SIZE_T offset, auto v0, auto v1, auto v2, auto v3) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            storeVec(offset, v0);
            storeVec(offset + 16u, v1);
            storeVec(offset + 32u, v2);
            storeVec(offset + 48u, v3);
            hashVec2(v0, v1);
            hashVec2(v2, v3);
#else
            (void)offset; (void)v0; (void)v1; (void)v2; (void)v3;
#endif
        },
        [&](SIZE_T offset, auto v0, auto v1) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
            storeVec(offset, v0);
            storeVec(offset + 16u, v1);
            hashVec2(v0, v1);
#else
            (void)offset; (void)v0; (void)v1;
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
                a0 = std::rotl(a0 ^ w, 27) * kUmaDigestP0;
                a1 = std::rotl(a1 + w, 29) * kUmaDigestP1;
                i += 8u;
            }
            if (i < rem) {
                uint64_t tail = 0ull;
                const size_t tailBytes = static_cast<size_t>(rem - i);
                std::memcpy(&tail, tailSrc + i, tailBytes);
                if constexpr (CopyToDst) {
                    std::memcpy(tailDst + i, &tail, tailBytes);
                }
                a2 = std::rotl(a2 ^ tail, 31) * kUmaDigestP2;
                a3 = std::rotl(a3 + tail, 25) * kUmaDigestP3;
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
    if (!IsValidUmaByteRange(address, static_cast<UINT64>(len))) {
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
        const UINT alignMask = useAvx2 ? 31u : 15u;
        const UINT headEnd = (std::min)(alignedLen, (z + alignMask) & ~alignMask);
        const uint64_t zero64 = 0ull;
        while (z + 8u <= headEnd) {
            std::memcpy(dst + z, &zero64, 8u);
            z += 8u;
        }
        while (z < headEnd) {
            dst[z++] = std::byte{0};
        }
        if (useAvx2) {
            const __m256i z256 = _mm256_setzero_si256();
            while (z + 32u <= alignedLen) {
                _mm256_store_si256(reinterpret_cast<__m256i*>(dst + z), z256);
                z += 32u;
            }
        } else {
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
    if (!dst || alignedLen < len || !IsValidUmaByteRange(address, static_cast<UINT64>(len))) {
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
    if (!dst || alignedLen < len || !IsValidUmaByteRange(address, static_cast<UINT64>(len))) {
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
    if (!IsValidUmaByteRange(address, copyBytes)) {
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

inline UINT64 RoundUploadRecycleBucketBytes(UINT64 allocBytes) noexcept
{
    constexpr UINT64 kMinBucketBytes = 64ull * 1024ull;
    constexpr UINT64 kMaxBucketBytes = 16ull * 1024ull * 1024ull;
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
    constexpr UINT64 kStep = 2ull * 1024ull * 1024ull;
    return (std::min)(kMaxBucketBytes, ((allocBytes + kStep - 1ull) / kStep) * kStep);
}

struct UmaBufferSlabPoolStats {
    // Dynamic-ring counters read by descriptor revival and telemetry.
    uint64_t liveDynamicSlabs = 0ull;      // Active transient mutating UPLOAD slabs (<= 8 x 4 MiB)
    uint64_t detachedSlabs = 0ull;         // Dynamic slabs awaiting mirror flush
    uint64_t totalDynDetached = 0ull;
    uint64_t exactHits = 0ull;
    uint64_t coverHits = 0ull;
    uint64_t largeCoverHits = 0ull;
    uint64_t missStatic = 0ull;
    uint64_t missDynamic = 0ull;
    uint64_t promotedPages = 0ull;
    uint64_t staticCopiedBytes = 0ull;
    uint64_t dynamicCopiedBytes = 0ull;
    // P0-M3 / P08 Sparse Geometry Buffer metrics (256 MiB Reserved arenas + 1 MiB chunks).
    uint64_t sparseArenas = 0ull;
    uint64_t sparseMappedChunks = 0ull;
    uint64_t sparsePeakMappedChunks = 0ull;
    uint64_t sparseMappedBytes = 0ull;
    uint64_t sparseUsedBytes = 0ull;
    uint64_t sparseFreeBytes = 0ull;
    uint64_t sparseLivePieces = 0ull;
    uint64_t sparseRestingPieces = 0ull;
    uint64_t sparseChunksUnmapped = 0ull;
    uint64_t sparseHeapBytes = 0ull;
    uint64_t sparseUploadRingBytes = 0ull;
    uint64_t sparseXmemReclaimed = 0ull;
    uint64_t sparseMutatedRetired = 0ull;
    uint64_t sparseHwFallback = 0ull;
    uint64_t sparseDeferredUnmapsPending = 0ull;
    uint64_t sparseImmediateRemapWaits = 0ull;
};

UINT64 TrimUmaBufferSlabPoolForOwner(
    const void* ownerResolver, bool fullReset = false, bool aggressive = false, bool urgentDetached = false) noexcept;
void FlushUmaBufferSlabPoolDetachedForOwner(const void* ownerResolver, UINT64 curXmemGen = 0ull) noexcept;
// Metadata-only invalidation (mapTitleRanges / unmapCpuRanges / CreateUmaResource):
// clears CPU lookup caches ONLY and NEVER retires or frees live GPU sparse offsets.
void InvalidateUmaBufferSlabPoolRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept;
// Confirmed XMem unmap retirement: clears lookup metadata AND retires intersecting
// static sparse pieces into the 3D-frame + ms + descriptor-purge gated resting queue.
// Call ONLY on confirmed unmapTitleRanges AFTER descBridge->PurgeUnmappedNativeViews(...).
void RetireUnmappedUmaBufferSlabRanges(const std::pair<UINT64, UINT64>* ranges, size_t count) noexcept;
// Advances the sparse geometry 3D scene-frame retirement clock.
// Call ONLY on confirmed 3D scene presents (never on 1 ms UI-only PresentX frames).
void NotifyUmaBufferSlab3dPresent(UINT64 scene3dFrameIndex = 0ull) noexcept;
// Drains retired VA ranges awaiting descriptor-mirror purge:
// - outUnmapPurgeRanges: dead XMem-unmapped ranges for PurgeUnmappedNativeViews ONLY.
// - outMutationRebindRanges (optional): in-place CPU-mutated ranges still readable in XMem
//   that need NotifyTitleVaResourceCreated so cached descriptors re-decode into dynamic tier.
// Returns a monotonic batch token to pass to AcknowledgeUmaBufferSlabDescriptorPurge once purged.
UINT64 DrainUmaBufferSlabDescriptorPurgeRanges(
    std::vector<std::pair<UINT64, UINT64>>& outUnmapPurgeRanges,
    std::vector<std::pair<UINT64, UINT64>>* outMutationRebindRanges = nullptr) noexcept;
void AcknowledgeUmaBufferSlabDescriptorPurge(UINT64 purgeSeq) noexcept;
UINT64 GetUmaBufferSlabBytes() noexcept;
UmaBufferSlabPoolStats SnapshotUmaBufferSlabPoolStats() noexcept;
HRESULT FlushSparseGeometryUploadsCpuWait(ID3D12Device* device) noexcept;
using BufferSlabClockMsFn = ULONGLONG(*)() noexcept;
void SetUmaBufferSlabPoolClock(BufferSlabClockMsFn fn) noexcept;

// Bounded, persistently-mapped, size-bucketed recycle pool for large (>= 64 KiB)
// UMA UPLOAD buffers evicted from GetOrCreateUploadBuffer.
// Only recycles buffers whose COM refcount == 1 (zero in-flight GPU keepAlive,
// zero descriptor mirror records, zero active callers) after eviction callbacks ran.
class UmaUploadRecyclePool final {
public:
    static constexpr UINT64 kMinRecycleBytes = 64ull * 1024ull;
    static constexpr UINT64 kMaxRecycleBytes = 4ull * 1024ull * 1024ull;
    static constexpr UINT64 kMaxPooledBytes = 4ull * 1024ull * 1024ull;
    static constexpr size_t kMaxPooledCount = 4u;

    static UmaUploadRecyclePool& Instance() noexcept
    {
        static auto* s_instance = new UmaUploadRecyclePool();
        return *s_instance;
    }

    ~UmaUploadRecyclePool() noexcept
    {
        std::vector<PooledEntry> toDestroy;
        { std::lock_guard<std::mutex> lock(mutex_); DrainAllLocked(toDestroy); }
        DestroyOutsideLock(toDestroy);
    }

    bool Acquire(const void* ownerResolver, ID3D12Device* device, UINT64 ownerEpoch,
                 UINT64 bucketBytes, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                 std::byte*& outMapped) noexcept
    {
        outRes.Reset();
        outMapped = nullptr;
        if (pool_core::IsProcessShuttingDown() || !ownerResolver || !device ||
            bucketBytes < kMinRecycleBytes || bucketBytes > kMaxRecycleBytes) {
            return false;
        }
        std::vector<PooledEntry> toDestroy;
        PooledEntry hit{};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            EnsureOwnerLocked(ownerResolver, device, ownerEpoch, toDestroy);
            for (size_t i = pool_.size(); i > 0u; --i) {
                if (pool_[i - 1u].capacityBytes == bucketBytes) {
                    hit = std::move(pool_[i - 1u]);
                    pool_.erase(pool_.begin() + static_cast<ptrdiff_t>(i - 1u));
                    pooledBytes_ = (pooledBytes_ >= hit.capacityBytes) ? (pooledBytes_ - hit.capacityBytes) : 0ull;
                    break;
                }
            }
        }
        if (hit.accounted) {
            pool_core::RecordBudgetFree(pool_core::PoolBudgetKind::Staging, hit.capacityBytes, hit.budgetWeak, hit.accounted);
        }
        DestroyOutsideLock(toDestroy);
        if (!hit.resource || !hit.mapped) return false;
        outRes = std::move(hit.resource);
        outMapped = hit.mapped;
        return true;
    }

    void RegisterMapped(const void* ownerResolver, ID3D12Device* device, UINT64 ownerEpoch,
                        ID3D12Resource* res, std::byte* mapped, UINT64 capacityBytes) noexcept
    {
        if (pool_core::IsProcessShuttingDown() || !ownerResolver || !device || !res || !mapped ||
            capacityBytes < kMinRecycleBytes || capacityBytes > kMaxRecycleBytes) {
            return;
        }
        std::vector<PooledEntry> toDestroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            EnsureOwnerLocked(ownerResolver, device, ownerEpoch, toDestroy);
            try { mappedRegistry_[res] = MappedMeta{mapped, capacityBytes}; } catch (...) {}
        }
        DestroyOutsideLock(toDestroy);
    }

    bool TryRecycleOrForget(const void* ownerResolver, ID3D12Device* device, UINT64 ownerEpoch,
                            Microsoft::WRL::ComPtr<ID3D12Resource>& inOutRes) noexcept
    {
        if (!inOutRes || pool_core::IsProcessShuttingDown()) return false;
        ID3D12Resource* const raw = inOutRes.Get();
        std::vector<PooledEntry> toDestroy;
        bool recycled = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ownerResolver_ != ownerResolver || ownerDevice_ != device || ownerEpoch_ != ownerEpoch) {
                mappedRegistry_.erase(raw);
                return false;
            }
            const auto mit = mappedRegistry_.find(raw);
            if (mit == mappedRegistry_.end()) return false;
            const MappedMeta meta = mit->second;
            if (!meta.mapped || meta.capacityBytes < kMinRecycleBytes ||
                meta.capacityBytes > kMaxRecycleBytes || meta.capacityBytes > kMaxPooledBytes ||
                !pool_core::IsComExclusivelyOwned(raw)) {
                mappedRegistry_.erase(mit);
                return false;
            }
            while (!pool_.empty() && (pooledBytes_ + meta.capacityBytes > kMaxPooledBytes || pool_.size() >= kMaxPooledCount)) {
                EvictOldestLocked(toDestroy);
            }
            PooledEntry entry{std::move(inOutRes), meta.mapped, meta.capacityBytes, {}, false};
            pool_core::RecordBudgetAlloc(pool_core::PoolBudgetKind::Staging, entry.capacityBytes, entry.budgetWeak, entry.accounted);
            try {
                pool_.push_back(std::move(entry));
                pooledBytes_ += meta.capacityBytes;
                recycled = true;
            } catch (...) {
                pool_core::RecordBudgetFree(pool_core::PoolBudgetKind::Staging, entry.capacityBytes, entry.budgetWeak, entry.accounted);
                inOutRes = std::move(entry.resource);
                mappedRegistry_.erase(raw);
            }
        }
        DestroyOutsideLock(toDestroy);
        return recycled;
    }

    void ForgetDropped(const std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped) noexcept
    {
        if (dropped.empty()) return;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& r : dropped) if (r) mappedRegistry_.erase(r.Get());
    }

    void TrimTo(const void* ownerResolver, UINT64 targetBytes) noexcept
    {
        std::vector<PooledEntry> toDestroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ownerResolver_ != ownerResolver) return;
            while (!pool_.empty() && pooledBytes_ > targetBytes) EvictOldestLocked(toDestroy);
        }
        DestroyOutsideLock(toDestroy);
    }

    void ReleaseForDevice(ID3D12Device* device) noexcept
    {
        if (!device) return;
        std::vector<PooledEntry> toDestroy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ownerDevice_ != device) return;
            DrainAllLocked(toDestroy);
        }
        DestroyOutsideLock(toDestroy);
    }

private:
    struct MappedMeta { std::byte* mapped = nullptr; UINT64 capacityBytes = 0ull; };
    struct PooledEntry {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::byte* mapped = nullptr;
        UINT64 capacityBytes = 0ull;
        std::weak_ptr<ScarlettVramBudget> budgetWeak;
        bool accounted = false;
    };

    static void DestroyEntry(PooledEntry& item, bool shuttingDown) noexcept
    {
        if (!shuttingDown) {
            if (item.resource && item.mapped) pool_core::SafeUnmapIfSoleOwner(item.resource.Get(), item.mapped);
            pool_core::RecordBudgetFree(pool_core::PoolBudgetKind::Staging, item.capacityBytes, item.budgetWeak, item.accounted);
        }
        pool_core::SafeReleaseComOnTeardown(item.resource);
        item.mapped = nullptr;
    }

    static void DestroyOutsideLock(std::vector<PooledEntry>& items) noexcept
    {
        const bool sd = pool_core::IsProcessShuttingDown();
        for (auto& e : items) DestroyEntry(e, sd);
        items.clear();
    }

    void QueueDestroyLocked(PooledEntry&& entry, std::vector<PooledEntry>& toDestroy) noexcept
    {
        if (!entry.resource) return;
        try { toDestroy.push_back(std::move(entry)); } catch (...) { DestroyEntry(entry, pool_core::IsProcessShuttingDown()); }
    }

    void DrainAllLocked(std::vector<PooledEntry>& toDestroy) noexcept
    {
        for (auto& e : pool_) QueueDestroyLocked(std::move(e), toDestroy);
        pool_.clear();
        mappedRegistry_.clear();
        pooledBytes_ = 0ull;
        ownerResolver_ = nullptr;
        ownerDevice_ = nullptr;
        ownerEpoch_ = 0ull;
    }

    void EnsureOwnerLocked(const void* ownerResolver, ID3D12Device* device, UINT64 ownerEpoch,
                           std::vector<PooledEntry>& toDestroy) noexcept
    {
        if (ownerResolver_ == ownerResolver && ownerDevice_ == device && ownerEpoch_ == ownerEpoch) return;
        DrainAllLocked(toDestroy);
        ownerResolver_ = ownerResolver;
        ownerDevice_ = device;
        ownerEpoch_ = ownerEpoch;
    }

    void EvictOldestLocked(std::vector<PooledEntry>& toDestroy) noexcept
    {
        if (pool_.empty()) return;
        PooledEntry victim = std::move(pool_.front());
        pool_.erase(pool_.begin());
        if (victim.resource) mappedRegistry_.erase(victim.resource.Get());
        pooledBytes_ = (pooledBytes_ >= victim.capacityBytes) ? (pooledBytes_ - victim.capacityBytes) : 0ull;
        QueueDestroyLocked(std::move(victim), toDestroy);
    }

    std::mutex mutex_;
    const void* ownerResolver_ = nullptr;
    ID3D12Device* ownerDevice_ = nullptr;
    UINT64 ownerEpoch_ = 0ull;
    std::vector<PooledEntry> pool_;
    std::unordered_map<ID3D12Resource*, MappedMeta> mappedRegistry_;
    UINT64 pooledBytes_ = 0ull;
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
