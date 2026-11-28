#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include <immintrin.h>
#include <intrin.h>
#include "../memory/scarlett_upload_policy.h"

namespace pc_compat {

namespace srv_backing {

inline std::atomic<uint64_t> g_cbvRingCreationEpoch{1ull};
inline std::atomic<uint64_t> g_tagBufCreationEpoch{1ull};
inline std::atomic<uint64_t> g_deferredTexTagCreationEpoch{1ull};

struct CbvSlabHeapStats {
    UINT64 gpuUploadSlabs = 0ull;
    UINT64 stdUploadSlabs = 0ull;
    UINT64 gpuUploadFallbacks = 0ull;
};

inline std::atomic<UINT64> g_cbvGpuUploadSlabs{0ull};
inline std::atomic<UINT64> g_cbvStdUploadSlabs{0ull};
inline std::atomic<UINT64> g_cbvGpuUploadFallbacks{0ull};

inline CbvSlabHeapStats SnapshotCbvSlabHeapStats() noexcept
{
    return CbvSlabHeapStats{
        g_cbvGpuUploadSlabs.load(std::memory_order_relaxed),
        g_cbvStdUploadSlabs.load(std::memory_order_relaxed),
        g_cbvGpuUploadFallbacks.load(std::memory_order_relaxed),
    };
}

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
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    uint64_t a0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(len);
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(len) * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (static_cast<uint64_t>(len) * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (static_cast<uint64_t>(len) * kP2);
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
        UINT i = 0u;
        while (i + 64u <= len) {
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            std::memcpy(&w4, src + i + 32u, 8u);
            std::memcpy(&w5, src + i + 40u, 8u);
            std::memcpy(&w6, src + i + 48u, 8u);
            std::memcpy(&w7, src + i + 56u, 8u);
            HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
            i += 64u;
        }
        while (i + 32u <= len) {
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            i += 32u;
        }
        while (i + 8u <= len) {
            uint64_t w = 0ull;
            std::memcpy(&w, src + i, 8u);
            a0 = std::rotl(a0 ^ w, 27) * kP0;
            a1 = std::rotl(a1 + w, 29) * kP1;
            i += 8u;
        }
        if (i < len) {
            uint64_t tail = 0ull;
            std::memcpy(&tail, src + i, static_cast<size_t>(len - i));
            a2 = std::rotl(a2 ^ tail, 31) * kP2;
            a3 = std::rotl(a3 + tail, 25) * kP3;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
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
    return 1;
}

// Internal pure-AVX2 / pure-SSE2 zero-stall copy+hash+tail-zero body (caller provides __try).
inline void CopyHashZeroCbvUnchecked(
    const std::byte* src, std::byte* dst, UINT len, UINT alignedLen,
    bool useAvx2, bool dstAligned16,
    uint64_t& outLo, uint64_t& outHi, uint64_t& outHeadWord, uint32_t& outTailLo) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    uint64_t a0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(len);
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(len) * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (static_cast<uint64_t>(len) * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (static_cast<uint64_t>(len) * kP2);
    uint64_t capturedHead = 0ull;
    uint32_t capturedTailLo = 0u;

    if (len >= 8u) {
        std::memcpy(&capturedHead, src, 8u);
    }
    if (len >= 12u) {
        std::memcpy(&capturedTailLo, src + (len - 4u), 4u);
    }

    UINT i = 0u;
#if defined(_M_X64) || defined(__x86_64__)
    if (useAvx2) {
        // Pure AVX2 sequential WC bursts + pure GPR 64-bit hashing (zero cross-lane extract stalls).
        while (i + 64u <= len) {
            const __m256i y0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
            const __m256i y1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 32u));
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i), y0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 32u), y1);
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            std::memcpy(&w4, src + i + 32u, 8u);
            std::memcpy(&w5, src + i + 40u, 8u);
            std::memcpy(&w6, src + i + 48u, 8u);
            std::memcpy(&w7, src + i + 56u, 8u);
            HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
            i += 64u;
        }
        if (i + 32u <= len) {
            const __m256i y0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i), y0);
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            i += 32u;
        }
    } else if (dstAligned16) {
        while (i + 64u <= len) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16u));
            const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 32u));
            const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 48u));
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), v0);
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 32u), v2);
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 48u), v3);
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            std::memcpy(&w4, src + i + 32u, 8u);
            std::memcpy(&w5, src + i + 40u, 8u);
            std::memcpy(&w6, src + i + 48u, 8u);
            std::memcpy(&w7, src + i + 56u, 8u);
            HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
            i += 64u;
        }
        if (i + 32u <= len) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16u));
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), v0);
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            i += 32u;
        }
    } else
#endif
    {
        while (i + 32u <= len) {
            uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
            std::memcpy(&w0, src + i, 8u);
            std::memcpy(&w1, src + i + 8u, 8u);
            std::memcpy(&w2, src + i + 16u, 8u);
            std::memcpy(&w3, src + i + 24u, 8u);
            std::memcpy(dst + i, &w0, 8u);
            std::memcpy(dst + i + 8u, &w1, 8u);
            std::memcpy(dst + i + 16u, &w2, 8u);
            std::memcpy(dst + i + 24u, &w3, 8u);
            HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
            i += 32u;
        }
    }
    while (i + 8u <= len) {
        uint64_t w = 0ull;
        std::memcpy(&w, src + i, 8u);
        std::memcpy(dst + i, &w, 8u);
        a0 = std::rotl(a0 ^ w, 27) * kP0;
        a1 = std::rotl(a1 + w, 29) * kP1;
        i += 8u;
    }
    if (i < len) {
        uint64_t tail = 0ull;
        const size_t rem = static_cast<size_t>(len - i);
        std::memcpy(&tail, src + i, rem);
        std::memcpy(dst + i, &tail, rem);
        a2 = std::rotl(a2 ^ tail, 31) * kP2;
        a3 = std::rotl(a3 + tail, 25) * kP3;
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
#endif
        while (z < alignedLen) {
            dst[z++] = std::byte{0};
        }
    }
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
#if defined(_M_X64) || defined(__x86_64__)
    if (useAvx2) {
        _mm256_zeroupper();
    }
#endif
    return ok;
}

// Single-pass SEH-guarded AVX2 WC copy + tail-zero for large (>8 KiB) unmemoized CBVs.
inline __declspec(noinline) bool SafeCopyZeroCbvNoHash(
    UINT64 address, std::byte* dst, UINT len, UINT alignedLen, bool useAvx2Hint) noexcept
{
    if (address == 0ull || !dst || len == 0u || alignedLen < len) {
        return false;
    }
    const UINT64 maxAddress = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (static_cast<UINT64>(len - 1u) > maxAddress - address) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(address));
    const bool useAvx2 = useAvx2Hint && ((reinterpret_cast<uintptr_t>(dst) & 31u) == 0u);
    bool ok = false;
    __try {
        UINT i = 0u;
#if defined(_M_X64) || defined(__x86_64__)
        if (useAvx2) {
            while (i + 64u <= len) {
                const __m256i y0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
                const __m256i y1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 32u));
                _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i), y0);
                _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 32u), y1);
                i += 64u;
            }
            while (i + 32u <= len) {
                const __m256i y0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
                _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i), y0);
                i += 32u;
            }
        }
#endif
        if (i < len) {
            std::memcpy(dst + i, src + i, static_cast<size_t>(len - i));
        }
        if (alignedLen > len) {
            std::memset(dst + len, 0, static_cast<size_t>(alignedLen - len));
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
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
            constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
            constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
            constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
            constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
            uint64_t a0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(len);
            uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(len) * kP0);
            uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (static_cast<uint64_t>(len) * kP1);
            uint64_t a3 = 0x94D049BB133111EBull ^ (static_cast<uint64_t>(len) * kP2);
            UINT i = 0u;
            while (i + 64u <= len) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
                std::memcpy(&w0, src + i, 8u);
                std::memcpy(&w1, src + i + 8u, 8u);
                std::memcpy(&w2, src + i + 16u, 8u);
                std::memcpy(&w3, src + i + 24u, 8u);
                HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
                std::memcpy(&w4, src + i + 32u, 8u);
                std::memcpy(&w5, src + i + 40u, 8u);
                std::memcpy(&w6, src + i + 48u, 8u);
                std::memcpy(&w7, src + i + 56u, 8u);
                HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
                i += 64u;
            }
            while (i + 32u <= len) {
                uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                std::memcpy(&w0, src + i, 8u);
                std::memcpy(&w1, src + i + 8u, 8u);
                std::memcpy(&w2, src + i + 16u, 8u);
                std::memcpy(&w3, src + i + 24u, 8u);
                HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
                i += 32u;
            }
            while (i + 8u <= len) {
                uint64_t w = 0ull;
                std::memcpy(&w, src + i, 8u);
                a0 = std::rotl(a0 ^ w, 27) * kP0;
                a1 = std::rotl(a1 + w, 29) * kP1;
                i += 8u;
            }
            if (i < len) {
                uint64_t tail = 0ull;
                std::memcpy(&tail, src + i, static_cast<size_t>(len - i));
                a2 = std::rotl(a2 ^ tail, 31) * kP2;
                a3 = std::rotl(a3 + tail, 25) * kP3;
            }
            uint64_t h0 = a0 ^ std::rotl(a2, 35);
            uint64_t h1 = a1 ^ std::rotl(a3, 33);
            h0 ^= h0 >> 33u;
            h0 *= 0xFF51AFD7ED558CCDull;
            h0 ^= h0 >> 33u;
            h1 ^= h1 >> 30u;
            h1 *= 0xBF58476D1CE4E5B9ull;
            h1 ^= h1 >> 27u;
            const uint64_t checkLo = h0 ^ (h1 >> 17u);
            const uint64_t checkHi = h1 ^ (h0 << 13u);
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = -1;
    }
#if defined(_M_X64) || defined(__x86_64__)
    if (avxUsed) {
        _mm256_zeroupper();
    }
#endif
    return result;
}

inline void HashUmaRangeUnchecked(
    const std::byte* p, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    UINT64 i = 0ull;
    while (i + 64ull <= len) {
        uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        uint64_t w4 = 0ull, w5 = 0ull, w6 = 0ull, w7 = 0ull;
        std::memcpy(&w0, p + i, 8u);
        std::memcpy(&w1, p + i + 8u, 8u);
        std::memcpy(&w2, p + i + 16u, 8u);
        std::memcpy(&w3, p + i + 24u, 8u);
        HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
        std::memcpy(&w4, p + i + 32u, 8u);
        std::memcpy(&w5, p + i + 40u, 8u);
        std::memcpy(&w6, p + i + 48u, 8u);
        std::memcpy(&w7, p + i + 56u, 8u);
        HashLaneStep4(w4, w5, w6, w7, a0, a1, a2, a3);
        i += 64ull;
    }
    while (i + 32ull <= len) {
        uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
        std::memcpy(&w0, p + i, 8u);
        std::memcpy(&w1, p + i + 8u, 8u);
        std::memcpy(&w2, p + i + 16u, 8u);
        std::memcpy(&w3, p + i + 24u, 8u);
        HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
        i += 32ull;
    }
    while (i + 8ull <= len) {
        uint64_t w = 0ull;
        std::memcpy(&w, p + i, 8u);
        a0 = std::rotl(a0 ^ w, 27) * kP0;
        a1 = std::rotl(a1 + w, 29) * kP1;
        i += 8ull;
    }
    if (i < len) {
        uint64_t tail = 0ull;
        std::memcpy(&tail, p + i, static_cast<size_t>(len - i));
        a2 = std::rotl(a2 ^ tail, 31) * kP2;
        a3 = std::rotl(a3 + tail, 25) * kP3;
    }
}

// Fast SEH-guarded 128-bit content digest for UMA upload buffers and UMA textures.
// When fullHash is true, hashes every byte in [address, address + copyBytes); otherwise
// hashes head (8 KiB), tail (8 KiB), and 64 evenly spaced 256-byte stripes across the span.
inline __declspec(noinline) bool SafeHashUmaBytes128(
    UINT64 address, UINT64 copyBytes, bool fullHash,
    uint64_t& outLo, uint64_t& outHi) noexcept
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
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    uint64_t a0 = 0xCBF29CE484222325ull ^ copyBytes;
    uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (copyBytes * kP0);
    uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (copyBytes * kP1);
    uint64_t a3 = 0x94D049BB133111EBull ^ (copyBytes * kP2);

    __try {
        constexpr UINT64 kEdgeBytes = 8192ull;
        constexpr UINT64 kStripeBytes = 256ull;
        constexpr UINT64 kStripeCount = 64ull;
        if (fullHash || copyBytes <= (kEdgeBytes * 2ull + kStripeCount * kStripeBytes)) {
            HashUmaRangeUnchecked(src, copyBytes, a0, a1, a2, a3);
        } else {
            HashUmaRangeUnchecked(src, kEdgeBytes, a0, a1, a2, a3);
            const UINT64 interiorStart = kEdgeBytes;
            const UINT64 interiorSpan = copyBytes - kEdgeBytes * 2ull;
            if (interiorSpan >= kStripeBytes) {
                const UINT64 step = (interiorSpan - kStripeBytes) / (kStripeCount - 1ull);
                for (UINT64 s = 0ull; s < kStripeCount; ++s) {
                    const UINT64 off = interiorStart + s * step;
                    HashUmaRangeUnchecked(src + off, kStripeBytes, a0, a1, a2, a3);
                }
            }
            HashUmaRangeUnchecked(src + (copyBytes - kEdgeBytes), kEdgeBytes, a0, a1, a2, a3);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }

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
    return true;
}

// 64-way SRWLOCK-sharded content-digest cache for cached UMA upload buffers so unchanged
// static buffers skip Map/memcpy/Unmap while mutated dynamic buffers refresh coherently
// without torn concurrent writes.
class UmaUploadBufferDigestCache final {
public:
    static constexpr size_t kShardCount = 64u;
    static_assert((kShardCount & (kShardCount - 1u)) == 0u);

    static UmaUploadBufferDigestCache& Instance() noexcept
    {
        static auto* s_instance = new UmaUploadBufferDigestCache();
        return *s_instance;
    }

    bool Matches(ID3D12Resource* res, UINT64 titleAddr, UINT64 copyBytes,
                 uint64_t digestLo, uint64_t digestHi) noexcept
    {
        if (!res) {
            return false;
        }
        auto& shard = shards_[ShardIndex(res)];
        SharedSrwLockGuard guard(shard.lock);
        const auto it = shard.entries.find(res);
        if (it == shard.entries.end()) {
            return false;
        }
        const Entry& e = it->second;
        return e.titleAddr == titleAddr &&
               e.copyBytes == copyBytes &&
               e.digestLo == digestLo &&
               e.digestHi == digestHi;
    }

    SRWLOCK& ShardLock(ID3D12Resource* res) noexcept
    {
        return shards_[ShardIndex(res)].lock;
    }

    void UpdateLocked(ID3D12Resource* res, UINT64 titleAddr, UINT64 copyBytes,
                      bool hasDigest, uint64_t digestLo, uint64_t digestHi) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        if (!hasDigest) {
            shard.entries.erase(res);
            return;
        }
        try {
            shard.entries[res] = Entry{titleAddr, copyBytes, digestLo, digestHi};
        } catch (...) {
            shard.entries.erase(res);
        }
    }

    void Erase(ID3D12Resource* res) noexcept
    {
        if (!res) {
            return;
        }
        auto& shard = shards_[ShardIndex(res)];
        ExclusiveSrwLockGuard guard(shard.lock);
        shard.entries.erase(res);
    }

private:
    struct Entry {
        UINT64 titleAddr = 0ull;
        UINT64 copyBytes = 0ull;
        uint64_t digestLo = 0ull;
        uint64_t digestHi = 0ull;
    };

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line padding per shard
#endif
    struct alignas(64) Shard {
        SRWLOCK lock = SRWLOCK_INIT;
        std::unordered_map<ID3D12Resource*, Entry> entries;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    static size_t ShardIndex(ID3D12Resource* res) noexcept
    {
        const uintptr_t p = reinterpret_cast<uintptr_t>(res);
        return static_cast<size_t>((p >> 6u) ^ (p >> 14u)) & (kShardCount - 1u);
    }

    std::array<Shard, kShardCount> shards_{};
};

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

} // namespace srv_backing

inline HRESULT ScarlettSrvBackingResolver::EnsureCbvSlab(
    size_t slabIdx,
    srv_backing::CbvRingState*& outState,
    std::byte*& outMapped,
    D3D12_GPU_VIRTUAL_ADDRESS& outGpuBase) noexcept
{
    outState = nullptr;
    outMapped = nullptr;
    outGpuBase = 0ull;
    if (!device_ || slabIdx >= srv_backing::kCbvRingMaxSlabs) {
        return E_INVALIDARG;
    }

    bool newlyCreatedSlab = false;
    bool createdGpuUploadSlab = false;
    bool fellBackFromGpuUpload = false;
    std::shared_ptr<ScarlettVramBudget> probeBudget;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        probeBudget = vramBudget_;
    }
    {
        std::unique_lock<std::shared_mutex> initLock(cbvStagingMutex_);
        if (!cbvState_) {
            try {
                cbvState_ = std::make_unique<srv_backing::CbvRingState>();
            } catch (...) {
                return E_OUTOFMEMORY;
            }
            cbvStatePtr_.store(cbvState_.get(), std::memory_order_release);
        }
        srv_backing::CbvRingState* state = cbvState_.get();
        std::byte* existingMapped = state->slabMapped[slabIdx].load(std::memory_order_relaxed);
        if (!existingMapped) {
            const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kCbvRingBytes, 1, 1, 1,
                                           DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                           D3D12_RESOURCE_FLAG_NONE};
            const D3D12_RANGE noRead{0, 0};
            auto tryCreateAndMap = [&](D3D12_HEAP_TYPE heapType,
                                       D3D12_RESOURCE_STATES initialState,
                                       Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                                       void*& outMappedPtr,
                                       D3D12_GPU_VIRTUAL_ADDRESS& outBaseVa) noexcept -> HRESULT {
                outRes.Reset();
                outMappedPtr = nullptr;
                outBaseVa = 0ull;
                const D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                 D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                const HRESULT hr = device_->CreateCommittedResource(
                    &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr,
                    IID_PPV_ARGS(outRes.GetAddressOf()));
                if (FAILED(hr) || !outRes) {
                    outRes.Reset();
                    return FAILED(hr) ? hr : E_FAIL;
                }
                const HRESULT mapHr = outRes->Map(0u, &noRead, &outMappedPtr);
                if (FAILED(mapHr) || !outMappedPtr) {
                    outMappedPtr = nullptr;
                    outRes.Reset();
                    return FAILED(mapHr) ? mapHr : E_FAIL;
                }
                outBaseVa = outRes->GetGPUVirtualAddress();
                if (outBaseVa == 0ull) {
                    outRes->Unmap(0u, &noRead);
                    outMappedPtr = nullptr;
                    outRes.Reset();
                    return E_FAIL;
                }
                return S_OK;
            };

            Microsoft::WRL::ComPtr<ID3D12Resource> created;
            void* mapped = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS gpuBase = 0ull;
            HRESULT createHr = E_FAIL;
            bool hasLocalUploadRoom = true;
            if (probeBudget) {
                try {
                    hasLocalUploadRoom = probeBudget->HasLocalUploadRoom(kCbvRingBytes);
                } catch (...) {
                    hasLocalUploadRoom = false;
                }
            }
            if (pc_compat::UseGpuUploadForDynamicBuffer(device_.Get()) && hasLocalUploadRoom) {
                createHr = tryCreateAndMap(
                    D3D12_HEAP_TYPE_GPU_UPLOAD, D3D12_RESOURCE_STATE_COMMON,
                    created, mapped, gpuBase);
                if (SUCCEEDED(createHr)) {
                    createdGpuUploadSlab = true;
                } else {
                    fellBackFromGpuUpload = true;
                }
            }
            if (FAILED(createHr)) {
                createHr = tryCreateAndMap(
                    D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                    created, mapped, gpuBase);
                if (FAILED(createHr)) {
                    return createHr;
                }
            }
            cbvSlabs_[slabIdx] = std::move(created);
            existingMapped = static_cast<std::byte*>(mapped);
            state->slabGpuBase[slabIdx].store(gpuBase, std::memory_order_release);
            if (slabIdx == 0u) {
                state->cursor.store(0ull, std::memory_order_relaxed);
                srv_backing::g_cbvRingCreationEpoch.fetch_add(1ull, std::memory_order_release);
            }
            state->slabMapped[slabIdx].store(existingMapped, std::memory_order_release);
            if (slabIdx == 0u) {
                std::atomic_ref<std::byte*>(cbvRingMapped_).store(existingMapped, std::memory_order_release);
            }
            newlyCreatedSlab = true;
        }
        outState = state;
        outMapped = existingMapped;
        outGpuBase = state->slabGpuBase[slabIdx].load(std::memory_order_relaxed);
    }
    if (newlyCreatedSlab) {
        if (createdGpuUploadSlab) {
            srv_backing::g_cbvGpuUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
        } else {
            srv_backing::g_cbvStdUploadSlabs.fetch_add(1ull, std::memory_order_relaxed);
            if (fellBackFromGpuUpload) {
                srv_backing::g_cbvGpuUploadFallbacks.fetch_add(1ull, std::memory_order_relaxed);
            }
        }
        std::shared_ptr<ScarlettVramBudget> budget;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (createdGpuUploadSlab) {
                cbvRingAccountedL1Bytes_ += kCbvRingBytes;
            } else {
                cbvRingAccountedL0Bytes_ += kCbvRingBytes;
            }
            budget = vramBudget_;
        }
        if (budget) {
            if (createdGpuUploadSlab) {
                budget->RecordPooledGpuUploadAlloc(kCbvRingBytes);
            } else {
                budget->RecordStagingAlloc(kCbvRingBytes);
            }
        }
    }
    return (outState && outMapped && outGpuBase != 0ull) ? S_OK : E_FAIL;
}

// Stages a title UMA constant buffer (including Xbox 16B/64B-aligned sizes
// such as 96B, 128B, 480B) into a 256-byte-aligned Desktop UPLOAD ring so
// CreateConstantBufferView succeeds with real uniform data and 0 Debug errors.
// Unmapped/unreadable addresses fail cleanly (E_NOINTERFACE) without touching GPU.
inline HRESULT ScarlettSrvBackingResolver::StageConstantBufferView(
    UINT64 titleAddr, UINT titleSizeBytes,
    D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc) noexcept
{
    outDesc = {};
    if (!device_ || !titleAddr || !titleSizeBytes || titleSizeBytes > kMaxCbvBytes) {
        cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
        return E_INVALIDARG;
    }
    const UINT alignedSize = static_cast<UINT>(srv_backing::AlignUp256(titleSizeBytes));
    if (alignedSize == 0u || alignedSize > kMaxCbvBytes) {
        cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
        return E_INVALIDARG;
    }

    // Multi-slab ring: starts with 1 x 4 MiB slab and lazily grows up to 8 x 4 MiB = 32 MiB
    // as cursor advances (24 MiB safe memo window, 8 MiB safety margin).
    // 64 KiB per-thread slices cut shared cursor atomics 4x and divide 4 MiB evenly (0 boundary splits).
    constexpr UINT64 kCbvTotalRingBytes = kCbvRingBytes * static_cast<UINT64>(srv_backing::kCbvRingMaxSlabs);
    constexpr UINT64 kCbvSliceBytes = 64ull * 1024ull;
    constexpr UINT64 kCbvMemoSafeWindowBytes = (kCbvTotalRingBytes * 3ull) / 4ull;
    constexpr UINT64 kCbvMemoCursorRefreshMargin = 2ull * 1024ull * 1024ull;
    static_assert((kCbvRingBytes & (kCbvRingBytes - 1ull)) == 0ull);
    static_assert((srv_backing::kCbvRingMaxSlabs & (srv_backing::kCbvRingMaxSlabs - 1u)) == 0u);
    static_assert((kCbvRingBytes % kCbvSliceBytes) == 0ull);
    static_assert(kCbvSliceBytes >= kMaxCbvBytes);
    static_assert(kCbvTotalRingBytes - kCbvMemoSafeWindowBytes >= 4ull * 1024ull * 1024ull);

    // Lock-free hot path: acquire-load slab-0 gate; take mutex only on one-time cold init.
    std::byte* mappedBase0 =
        std::atomic_ref<std::byte*>(cbvRingMapped_).load(std::memory_order_acquire);
    if (!mappedBase0) {
        // Cold path: verify readability before creating the GPU upload ring so
        // unmapped addresses fail cleanly without allocating VRAM.
        std::byte probeByte{};
        if (!srv_backing::SafeSehReadAddress(titleAddr, &probeByte, 1u)) {
            cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
            return E_NOINTERFACE;
        }
        srv_backing::CbvRingState* initState = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS gpuBase0 = 0ull;
        const HRESULT initHr = EnsureCbvSlab(0u, initState, mappedBase0, gpuBase0);
        if (FAILED(initHr) || !initState || !mappedBase0) {
            cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
            return FAILED(initHr) ? initHr : E_FAIL;
        }
    }

    const uint64_t ringEpoch = srv_backing::g_cbvRingCreationEpoch.load(std::memory_order_acquire);

    // Consolidated single-TLS CBV staging state (zero dynamic destructors, 1 TLS lookup per call).
    constexpr uint32_t kCbvExactStatThreshold = 64u;
    constexpr uint32_t kCbvStatFlushBatch = 256u;
    constexpr UINT kMaxCbvMemoBytes = 8192u;
    constexpr size_t kTlCbvMemoSets = 2048u;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional 64-byte single-cache-line memo slot
#endif
    struct alignas(64) TlCbvMemoEntry {
        uint64_t ownerEpochTag = 0ull; // Fused owner pointer ^ mixed ringEpoch
        UINT64 titleAddr = 0ull;
        uint64_t hashLo = 0ull;
        uint64_t hashHi = 0ull;
        uint64_t headWord = 0ull;
        UINT64 monotonicStart = 0ull;
        D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
        uint32_t tailWordLo = 0u;
        UINT16 titleSizeBytes = 0u;
        UINT16 alignedSize = 0u;
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    static_assert(sizeof(TlCbvMemoEntry) == 64u);
    struct TlCbvState {
        const ScarlettSrvBackingResolver* owner = nullptr;
        std::byte* mappedBase0 = nullptr;
        srv_backing::CbvRingState* state = nullptr;
        uint64_t ringEpoch = 0ull;
        UINT64 rawSliceStart = 0ull;
        std::byte* slabMapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS slabGpuBase = 0ull;
        UINT64 cursor = 0ull;
        UINT64 end = 0ull;
        UINT64 largeRawSliceStart = 0ull;
        std::byte* largeSlabMapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS largeSlabGpuBase = 0ull;
        UINT64 largeCursor = 0ull;
        UINT64 largeEnd = 0ull;
        UINT64 observedCursor = 0ull;
        uint32_t ownerStagedCount = 0u;
        uint32_t pendingStaged = 0u;
        uint32_t callsSinceCursorPoll = 0u;
        bool useAvx2 = false;
        bool avx2Checked = false;
        // bit 0: MRU way (0/1), bit 1: way0 promoted to L2, bit 2: way1 promoted to L2
        std::array<uint8_t, kTlCbvMemoSets> mruAndPromo{};
        std::array<std::array<TlCbvMemoEntry, 2u>, kTlCbvMemoSets> memo{};
    };
    static thread_local TlCbvState tlState{};

    if (!tlState.avx2Checked) {
        tlState.useAvx2 = srv_backing::HasAvx2Runtime();
        tlState.avx2Checked = true;
    }
    if (tlState.owner != this ||
        tlState.mappedBase0 != mappedBase0 ||
        tlState.ringEpoch != ringEpoch ||
        !tlState.state) {
        srv_backing::CbvRingState* curState = cbvStatePtr_.load(std::memory_order_acquire);
        if (!curState) {
            cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
            return E_FAIL;
        }
        tlState.owner = this;
        tlState.mappedBase0 = mappedBase0;
        tlState.state = curState;
        tlState.ringEpoch = ringEpoch;
        tlState.rawSliceStart = 0ull;
        tlState.slabMapped = nullptr;
        tlState.slabGpuBase = 0ull;
        tlState.cursor = 0ull;
        tlState.end = 0ull;
        tlState.largeRawSliceStart = 0ull;
        tlState.largeSlabMapped = nullptr;
        tlState.largeSlabGpuBase = 0ull;
        tlState.largeCursor = 0ull;
        tlState.largeEnd = 0ull;
        tlState.observedCursor = 0ull;
        tlState.ownerStagedCount = 0u;
        tlState.pendingStaged = 0u;
        tlState.callsSinceCursorPoll = 0u;
    }
    srv_backing::CbvRingState* const state = tlState.state;

    const auto recordCbvStaged = [&]() noexcept {
        if (tlState.ownerStagedCount < kCbvExactStatThreshold) {
            ++tlState.ownerStagedCount;
            cbvStaged_.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        const uint32_t pending = ++tlState.pendingStaged;
        if (pending >= kCbvStatFlushBatch) {
            tlState.pendingStaged = 0u;
            cbvStaged_.fetch_add(pending, std::memory_order_relaxed);
        }
    };

    auto pollObservedCursor = [&](bool force) noexcept -> UINT64 {
        if (force || ++tlState.callsSinceCursorPoll >= 64u || tlState.observedCursor == 0ull) {
            tlState.callsSinceCursorPoll = 0u;
            const UINT64 cur = state->cursor.load(std::memory_order_relaxed);
            if (cur > tlState.observedCursor) {
                tlState.observedCursor = cur;
            }
        }
        return tlState.observedCursor;
    };

    auto resolveSlabForRawPos = [&](UINT64 rawPos,
                                    std::byte*& outSlabMapped,
                                    D3D12_GPU_VIRTUAL_ADDRESS& outSlabGpuBase) noexcept -> HRESULT {
        const size_t slabIdx =
            static_cast<size_t>((rawPos / kCbvRingBytes) & (srv_backing::kCbvRingMaxSlabs - 1u));
        std::byte* m = state->slabMapped[slabIdx].load(std::memory_order_acquire);
        if (m) {
            outSlabMapped = m;
            outSlabGpuBase = state->slabGpuBase[slabIdx].load(std::memory_order_relaxed);
            return S_OK;
        }
        srv_backing::CbvRingState* dummyState = nullptr;
        return EnsureCbvSlab(slabIdx, dummyState, outSlabMapped, outSlabGpuBase);
    };

    const uint64_t ownerEpochTag =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)) ^
        (ringEpoch * 0x9E3779B97F4A7C15ull);

    const auto publishToSharedMemo = [&](size_t l2IdxArg,
                                         UINT64 monotonicVal,
                                         uint64_t hLo,
                                         uint64_t hHi,
                                         uint64_t headW,
                                         uint32_t tailW) noexcept {
        auto& l2 = state->sharedMemo[l2IdxArg];
        uint64_t seq = l2.seq.load(std::memory_order_relaxed);
        if ((seq & 1ull) == 0ull &&
            l2.seq.compare_exchange_strong(seq, seq + 1ull,
                                           std::memory_order_acquire,
                                           std::memory_order_relaxed)) {
            l2.ownerEpochTag.store(ownerEpochTag, std::memory_order_relaxed);
            l2.titleAddr.store(titleAddr, std::memory_order_relaxed);
            l2.hashLo.store(hLo, std::memory_order_relaxed);
            l2.hashHi.store(hHi, std::memory_order_relaxed);
            l2.headWord.store(headW, std::memory_order_relaxed);
            l2.monotonicStart.store(monotonicVal, std::memory_order_relaxed);
            const uint64_t packedSizeTail =
                static_cast<uint64_t>(static_cast<UINT16>(titleSizeBytes)) |
                (static_cast<uint64_t>(static_cast<UINT16>(alignedSize)) << 16u) |
                (static_cast<uint64_t>(tailW) << 32u);
            l2.sizeAndTail.store(packedSizeTail, std::memory_order_relaxed);
            l2.seq.store(seq + 2ull, std::memory_order_release);
        }
    };

    const bool useMemo = (titleSizeBytes <= kMaxCbvMemoBytes);
    TlCbvMemoEntry* memoSlot = nullptr;
    size_t setIdx = 0u;
    size_t targetWay = 0u;
    size_t l2Idx = 0u;
    bool l2MatchedAddr = false;

    if (useMemo) {
        uint64_t keyMix = titleAddr ^ (static_cast<uint64_t>(titleSizeBytes) * 0x9E3779B97F4A7C15ull);
        keyMix ^= keyMix >> 33u;
        keyMix *= 0xFF51AFD7ED558CCDull;
        keyMix ^= keyMix >> 33u;
        setIdx = static_cast<size_t>(keyMix) & (kTlCbvMemoSets - 1u);
        l2Idx = static_cast<size_t>(keyMix) & (srv_backing::kSharedCbvMemoSlots - 1u);
        auto& memoSet = tlState.memo[setIdx];
        size_t hitWay = 2u;
        for (size_t w = 0u; w < 2u; ++w) {
            const auto& e = memoSet[w];
            if (e.ownerEpochTag == ownerEpochTag &&
                e.titleAddr == titleAddr &&
                e.titleSizeBytes == titleSizeBytes &&
                e.alignedSize == alignedSize) {
                hitWay = w;
                break;
            }
        }
        if (hitWay < 2u) {
            targetWay = hitWay;
            memoSlot = &memoSet[hitWay];
            const UINT64 monotonicEnd = memoSlot->monotonicStart + static_cast<UINT64>(alignedSize);
            const bool nearBoundary =
                (tlState.observedCursor < monotonicEnd) ||
                ((tlState.observedCursor - memoSlot->monotonicStart) >=
                 (kCbvMemoSafeWindowBytes - kCbvMemoCursorRefreshMargin));
            const UINT64 curCursor = pollObservedCursor(nearBoundary);
            if (curCursor >= monotonicEnd &&
                (curCursor - memoSlot->monotonicStart) < kCbvMemoSafeWindowBytes) {
                // If this thread's slice has contiguous room and is not lapped, fuse verify+copy
                // into a single SEH frame so same-VA mutations avoid two noinline SEH calls.
                const bool sliceReady =
                    (tlState.slabMapped != nullptr &&
                     tlState.end > 0ull &&
                     tlState.cursor + alignedSize <= tlState.end &&
                     curCursor >= tlState.rawSliceStart &&
                     (curCursor - tlState.rawSliceStart) < kCbvMemoSafeWindowBytes);
                const uint8_t promoBit = static_cast<uint8_t>(2u << hitWay);
                const auto markHitAndMaybePromote = [&]() noexcept {
                    uint8_t curMeta = tlState.mruAndPromo[setIdx];
                    if ((curMeta & promoBit) == 0u) {
                        publishToSharedMemo(
                            l2Idx, memoSlot->monotonicStart, memoSlot->hashLo, memoSlot->hashHi,
                            memoSlot->headWord, memoSlot->tailWordLo);
                        curMeta |= promoBit;
                    }
                    tlState.mruAndPromo[setIdx] = static_cast<uint8_t>((curMeta & 0x6u) | static_cast<uint8_t>(hitWay));
                };
                if (sliceReady) {
                    const srv_backing::CbvVerifyExpect expect{
                        memoSlot->hashLo, memoSlot->hashHi, memoSlot->headWord,
                        memoSlot->tailWordLo, titleSizeBytes, alignedSize};
                    srv_backing::CbvHashResult hashRes{};
                    const int fused = srv_backing::SafeTryVerifyOrCopyCbv128(
                        titleAddr, tlState.slabMapped + tlState.cursor, expect, hashRes);
                    if (fused < 0) {
                        cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
                        return E_NOINTERFACE;
                    }
                    if (fused > 0) {
                        markHitAndMaybePromote();
                        outDesc.BufferLocation = memoSlot->gpuVa;
                        outDesc.SizeInBytes = alignedSize;
                        recordCbvStaged();
                        return S_OK;
                    }
                    // Mutated and already copied into tlState.slabMapped + tlState.cursor!
                    const UINT64 newMonotonic = tlState.rawSliceStart + tlState.cursor;
                    const D3D12_GPU_VIRTUAL_ADDRESS newGpuVa = tlState.slabGpuBase + tlState.cursor;
                    tlState.cursor += alignedSize;
                    memoSlot->hashLo = hashRes.hashLo;
                    memoSlot->hashHi = hashRes.hashHi;
                    memoSlot->headWord = hashRes.headWord;
                    memoSlot->tailWordLo = hashRes.tailWordLo;
                    memoSlot->monotonicStart = newMonotonic;
                    memoSlot->gpuVa = newGpuVa;
                    tlState.mruAndPromo[setIdx] =
                        static_cast<uint8_t>((tlState.mruAndPromo[setIdx] & ~promoBit & 0x6u) | static_cast<uint8_t>(hitWay));
                    outDesc.BufferLocation = newGpuVa;
                    outDesc.SizeInBytes = alignedSize;
                    recordCbvStaged();
                    return S_OK;
                }
                uint64_t checkLo = 0ull;
                uint64_t checkHi = 0ull;
                const int hashState = srv_backing::SafeHashCbv128(
                    titleAddr, titleSizeBytes, /*checkHead=*/(titleSizeBytes >= 8u),
                    memoSlot->headWord, memoSlot->tailWordLo, checkLo, checkHi);
                if (hashState < 0) {
                    cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
                    return E_NOINTERFACE;
                }
                if (hashState > 0 && checkLo == memoSlot->hashLo && checkHi == memoSlot->hashHi) {
                    markHitAndMaybePromote();
                    outDesc.BufferLocation = memoSlot->gpuVa;
                    outDesc.SizeInBytes = alignedSize;
                    recordCbvStaged();
                    return S_OK;
                }
            }
        } else {
            // Replace LRU way without swapping 64-byte structs.
            targetWay = ((tlState.mruAndPromo[setIdx] & 1u) == 0u) ? 1u : 0u;
            memoSlot = &memoSet[targetWay];

            // Read-only lock-free seqlock L2 lookup for cross-thread static/shared CBV reuse.
            const auto& l2 = state->sharedMemo[l2Idx];
            const uint64_t s1 = l2.seq.load(std::memory_order_acquire);
            if ((s1 & 1ull) == 0ull && s1 != 0ull) {
                const uint64_t l2Tag = l2.ownerEpochTag.load(std::memory_order_relaxed);
                const UINT64 l2Addr = l2.titleAddr.load(std::memory_order_relaxed);
                const uint64_t l2SizeTail = l2.sizeAndTail.load(std::memory_order_relaxed);
                const UINT16 l2TitleSize = static_cast<UINT16>(l2SizeTail & 0xFFFFull);
                const UINT16 l2AlignedSize = static_cast<UINT16>((l2SizeTail >> 16u) & 0xFFFFull);
                if (l2Tag == ownerEpochTag &&
                    l2Addr == titleAddr &&
                    l2TitleSize == titleSizeBytes &&
                    l2AlignedSize == alignedSize) {
                    l2MatchedAddr = true;
                    const uint64_t l2HashLo = l2.hashLo.load(std::memory_order_relaxed);
                    const uint64_t l2HashHi = l2.hashHi.load(std::memory_order_relaxed);
                    const uint64_t l2Head = l2.headWord.load(std::memory_order_relaxed);
                    const UINT64 l2Monotonic = l2.monotonicStart.load(std::memory_order_relaxed);
                    const uint32_t l2TailLo = static_cast<uint32_t>(l2SizeTail >> 32u);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (l2.seq.load(std::memory_order_relaxed) == s1) {
                        const UINT64 l2End = l2Monotonic + static_cast<UINT64>(alignedSize);
                        const bool nearBoundary =
                            (tlState.observedCursor < l2End) ||
                            ((tlState.observedCursor - l2Monotonic) >=
                             (kCbvMemoSafeWindowBytes - kCbvMemoCursorRefreshMargin));
                        const UINT64 curCursor = pollObservedCursor(nearBoundary);
                        if (curCursor >= l2End &&
                            (curCursor - l2Monotonic) < kCbvMemoSafeWindowBytes) {
                            const size_t l2SlabIdx = static_cast<size_t>(
                                (l2Monotonic / kCbvRingBytes) & (srv_backing::kCbvRingMaxSlabs - 1u));
                            const D3D12_GPU_VIRTUAL_ADDRESS l2SlabGpuBase =
                                state->slabGpuBase[l2SlabIdx].load(std::memory_order_acquire);
                            if (l2SlabGpuBase != 0ull) {
                                uint64_t checkLo = 0ull;
                                uint64_t checkHi = 0ull;
                                const int hashState = srv_backing::SafeHashCbv128(
                                    titleAddr, titleSizeBytes, /*checkHead=*/(titleSizeBytes >= 8u),
                                    l2Head, l2TailLo, checkLo, checkHi);
                                if (hashState < 0) {
                                    cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
                                    return E_NOINTERFACE;
                                }
                                if (hashState > 0 && checkLo == l2HashLo && checkHi == l2HashHi) {
                                    const D3D12_GPU_VIRTUAL_ADDRESS hitGpuVa =
                                        l2SlabGpuBase + (l2Monotonic & (kCbvRingBytes - 1ull));
                                    memoSlot->ownerEpochTag = ownerEpochTag;
                                    memoSlot->titleAddr = titleAddr;
                                    memoSlot->titleSizeBytes = static_cast<UINT16>(titleSizeBytes);
                                    memoSlot->alignedSize = static_cast<UINT16>(alignedSize);
                                    memoSlot->hashLo = l2HashLo;
                                    memoSlot->hashHi = l2HashHi;
                                    memoSlot->headWord = l2Head;
                                    memoSlot->tailWordLo = l2TailLo;
                                    memoSlot->monotonicStart = l2Monotonic;
                                    memoSlot->gpuVa = hitGpuVa;
                                    const uint8_t promoBit = static_cast<uint8_t>(2u << targetWay);
                                    tlState.mruAndPromo[setIdx] =
                                        static_cast<uint8_t>(((tlState.mruAndPromo[setIdx] & 0x6u) | promoBit) | static_cast<uint8_t>(targetWay));
                                    outDesc.BufferLocation = hitGpuVa;
                                    outDesc.SizeInBytes = alignedSize;
                                    recordCbvStaged();
                                    return S_OK;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    UINT64 monotonicStart = 0ull;
    std::byte* dstPtr = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpuVa = 0ull;
    uint8_t allocSliceKind = 0u; // 1 = normal slice, 2 = large slice

    // Preserve active small-CBV slice when a rare >16 KiB CBV does not fit in remaining space.
    const bool useDedicatedLargeSlice =
        (alignedSize > 16384u && tlState.slabMapped != nullptr &&
         tlState.end > 0ull && tlState.cursor + alignedSize > tlState.end);
    if (!useDedicatedLargeSlice) {
        bool needNewSlice = (tlState.slabMapped == nullptr ||
                             tlState.end == 0ull ||
                             tlState.cursor + alignedSize > tlState.end);
        if (!needNewSlice) {
            const UINT64 curCursor = pollObservedCursor(/*force=*/false);
            if (curCursor < tlState.rawSliceStart ||
                (curCursor - tlState.rawSliceStart) >= kCbvMemoSafeWindowBytes) {
                needNewSlice = true;
            }
        }
        if (needNewSlice) {
            if (tlState.pendingStaged > 0u) {
                const uint32_t pending = tlState.pendingStaged;
                tlState.pendingStaged = 0u;
                cbvStaged_.fetch_add(pending, std::memory_order_relaxed);
            }
            const UINT64 rawSliceStart = state->cursor.fetch_add(kCbvSliceBytes, std::memory_order_relaxed);
            std::byte* slabMapped = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS slabGpuBase = 0ull;
            const HRESULT slabHr = resolveSlabForRawPos(rawSliceStart, slabMapped, slabGpuBase);
            if (FAILED(slabHr) || !slabMapped || slabGpuBase == 0ull) {
                cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
                return FAILED(slabHr) ? slabHr : E_OUTOFMEMORY;
            }
            const UINT64 sliceOff = rawSliceStart & (kCbvRingBytes - 1ull);
            tlState.rawSliceStart = rawSliceStart;
            tlState.slabMapped = slabMapped + sliceOff;
            tlState.slabGpuBase = slabGpuBase + sliceOff;
            tlState.cursor = 0ull;
            tlState.end = kCbvSliceBytes;
            tlState.observedCursor = rawSliceStart + kCbvSliceBytes;
            tlState.callsSinceCursorPoll = 0u;
        }
        monotonicStart = tlState.rawSliceStart + tlState.cursor;
        dstPtr = tlState.slabMapped + tlState.cursor;
        gpuVa = tlState.slabGpuBase + tlState.cursor;
        tlState.cursor += alignedSize;
        allocSliceKind = 1u;
    } else {
        // Pack large CBVs (16 KiB < alignedSize <= 64 KiB) into a secondary 64 KiB TLS slice
        // so 20-32 KiB CBVs pack 2-3x per atomic cursor bump instead of burning a whole slice each.
        bool needNewLarge = (tlState.largeSlabMapped == nullptr ||
                             tlState.largeEnd == 0ull ||
                             tlState.largeCursor + alignedSize > tlState.largeEnd);
        if (needNewLarge) {
            const UINT64 rawStart = state->cursor.fetch_add(kCbvSliceBytes, std::memory_order_relaxed);
            std::byte* slabMapped = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS slabGpuBase = 0ull;
            const HRESULT slabHr = resolveSlabForRawPos(rawStart, slabMapped, slabGpuBase);
            if (FAILED(slabHr) || !slabMapped || slabGpuBase == 0ull) {
                cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
                return FAILED(slabHr) ? slabHr : E_OUTOFMEMORY;
            }
            const UINT64 sliceOff = rawStart & (kCbvRingBytes - 1ull);
            tlState.largeRawSliceStart = rawStart;
            tlState.largeSlabMapped = slabMapped + sliceOff;
            tlState.largeSlabGpuBase = slabGpuBase + sliceOff;
            tlState.largeCursor = 0ull;
            tlState.largeEnd = kCbvSliceBytes;
            if (rawStart + kCbvSliceBytes > tlState.observedCursor) {
                tlState.observedCursor = rawStart + kCbvSliceBytes;
            }
        }
        monotonicStart = tlState.largeRawSliceStart + tlState.largeCursor;
        dstPtr = tlState.largeSlabMapped + tlState.largeCursor;
        gpuVa = tlState.largeSlabGpuBase + tlState.largeCursor;
        tlState.largeCursor += alignedSize;
        allocSliceKind = 2u;
    }

    const auto rollbackAlloc = [&]() noexcept {
        if (allocSliceKind == 1u) {
            tlState.cursor -= alignedSize;
        } else if (allocSliceKind == 2u) {
            tlState.largeCursor -= alignedSize;
        }
    };
    if (useMemo) {
        uint64_t contentHashLo = 0ull;
        uint64_t contentHashHi = 0ull;
        uint64_t capturedHead = 0ull;
        uint32_t capturedTailLo = 0u;
        if (!srv_backing::SafeCopyAndHashCbv128(
                titleAddr, dstPtr, titleSizeBytes, alignedSize,
                contentHashLo, contentHashHi, capturedHead, capturedTailLo)) {
            rollbackAlloc();
            cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
            return E_NOINTERFACE;
        }
        memoSlot->ownerEpochTag = ownerEpochTag;
        memoSlot->titleAddr = titleAddr;
        memoSlot->titleSizeBytes = static_cast<UINT16>(titleSizeBytes);
        memoSlot->alignedSize = static_cast<UINT16>(alignedSize);
        memoSlot->hashLo = contentHashLo;
        memoSlot->hashHi = contentHashHi;
        memoSlot->headWord = capturedHead;
        memoSlot->tailWordLo = capturedTailLo;
        memoSlot->monotonicStart = monotonicStart;
        memoSlot->gpuVa = gpuVa;
        const uint8_t promoBit = static_cast<uint8_t>(2u << targetWay);
        tlState.mruAndPromo[setIdx] =
            static_cast<uint8_t>((tlState.mruAndPromo[setIdx] & ~promoBit & 0x6u) | static_cast<uint8_t>(targetWay));

        // Only refresh shared L2 memo here if l2 already tracked this VA (avoiding cross-core
        // cache-line bouncing on one-shot bump-allocated CBVs; L1 hits promote static CBVs).
        if (l2MatchedAddr) {
            publishToSharedMemo(
                l2Idx, monotonicStart, contentHashLo, contentHashHi, capturedHead, capturedTailLo);
            tlState.mruAndPromo[setIdx] |= promoBit;
        }
    } else {
        if (!srv_backing::SafeCopyZeroCbvNoHash(
                titleAddr, dstPtr, titleSizeBytes, alignedSize, tlState.useAvx2)) {
            rollbackAlloc();
            cbvFailed_.fetch_add(1u, std::memory_order_relaxed);
            return E_NOINTERFACE;
        }
    }
    outDesc.BufferLocation = gpuVa;
    outDesc.SizeInBytes = alignedSize;
    recordCbvStaged();
    return S_OK;
}

inline bool ScarlettSrvBackingResolver::QueryFormatSupport1(DXGI_FORMAT fmt, UINT& outSupport1) const noexcept
{
    outSupport1 = 0u;
    if (!device_) {
        return false;
    }
    const UINT fmtIndex = static_cast<UINT>(fmt);
    if (fmtIndex < kFormatSupportCacheSize) {
        const uint64_t cached = formatSupport1Cache_[fmtIndex].load(std::memory_order_acquire);
        if ((cached & kFormatSupportQueriedBit) != 0ull) {
            static std::atomic<size_t> s_nextFormatHitShard{0u};
            static thread_local const size_t tlFormatHitShard =
                s_nextFormatHitShard.fetch_add(1u, std::memory_order_relaxed) &
                (srv_backing::kFormatSupportHitShardCount - 1u);
            formatSupportCacheHitShards_[tlFormatHitShard].count.fetch_add(1u, std::memory_order_relaxed);
            if ((cached & kFormatSupportSucceededBit) == 0ull) {
                return false;
            }
            outSupport1 = static_cast<UINT>(cached & kFormatSupport1Mask);
            return true;
        }
    }

    formatSupportCacheMisses_.fetch_add(1u, std::memory_order_relaxed);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = fmt;
    const bool ok = SUCCEEDED(device_->CheckFeatureSupport(
        D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
    const UINT support1 = ok ? static_cast<UINT>(support.Support1) : 0u;
    if (fmtIndex < kFormatSupportCacheSize) {
        const uint64_t packed = kFormatSupportQueriedBit |
                                (ok ? kFormatSupportSucceededBit : 0ull) |
                                static_cast<uint64_t>(support1);
        formatSupport1Cache_[fmtIndex].store(packed, std::memory_order_release);
    }
    if (!ok) {
        return false;
    }
    outSupport1 = support1;
    return true;
}

inline bool ScarlettSrvBackingResolver::SupportsTypedBufferSrv(DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    UINT support1 = 0u;
    return QueryFormatSupport1(fmt, support1) &&
           (support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0u &&
           (support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0u;
}

inline bool ScarlettSrvBackingResolver::SupportsTextureSrv(D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || srv_backing::IsTypelessFormat(fmt)) {
        return false;
    }
    UINT dimBit = 0u;
    switch (dim) {
    case D3D12_RESOURCE_DIMENSION_TEXTURE1D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE1D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE2D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE2D; break;
    case D3D12_RESOURCE_DIMENSION_TEXTURE3D: dimBit = D3D12_FORMAT_SUPPORT1_TEXTURE3D; break;
    default: return false;
    }
    UINT support1 = 0u;
    if (!QueryFormatSupport1(fmt, support1)) {
        return false;
    }
    return (support1 & dimBit) != 0u &&
           (support1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) != 0u;
}

inline bool ScarlettSrvBackingResolver::SupportsMsaaTextureSrv(DXGI_FORMAT fmt) const noexcept
{
    if (fmt == DXGI_FORMAT_UNKNOWN || srv_backing::IsTypelessFormat(fmt) || srv_backing::IsBlockCompressedFormat(fmt)) {
        return false;
    }
    UINT support1 = 0u;
    if (!QueryFormatSupport1(fmt, support1)) {
        return false;
    }
    return (support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) != 0u &&
           (support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD) != 0u;
}

inline void ScarlettSrvBackingResolver::RetireResourceLocked(
    Microsoft::WRL::ComPtr<ID3D12Resource>&& res, UINT64 bytes,
    bool isTexture,
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>* droppedOut,
    UINT64* droppedTexBytesOut,
    UINT64* droppedBufBytesOut) noexcept
{
    if (!res) {
        return;
    }
    try {
        retiredResources_.push_back(RetiredResource{std::move(res), bytes, isTexture});
        retiredBytes_ += bytes;
        if (isTexture) {
            retiredTextureBytes_ += bytes;
        } else {
            retiredBufferBytes_ += bytes;
        }
        while (retiredResources_.size() > kRetiredRingMaxCount ||
               (retiredResources_.size() > 1u && retiredBytes_ > kRetiredRingMaxBytes)) {
            const UINT64 frontBytes = retiredResources_.front().bytes;
            const bool frontIsTex = retiredResources_.front().isTexture;
            retiredBytes_ = (retiredBytes_ >= frontBytes)
                ? (retiredBytes_ - frontBytes)
                : 0ull;
            if (frontIsTex) {
                retiredTextureBytes_ = (retiredTextureBytes_ >= frontBytes)
                    ? (retiredTextureBytes_ - frontBytes)
                    : 0ull;
                if (droppedTexBytesOut) {
                    *droppedTexBytesOut += frontBytes;
                }
            } else {
                retiredBufferBytes_ = (retiredBufferBytes_ >= frontBytes)
                    ? (retiredBufferBytes_ - frontBytes)
                    : 0ull;
                if (droppedBufBytesOut) {
                    *droppedBufBytesOut += frontBytes;
                }
            }
            if (droppedOut && retiredResources_.front().resource) {
                try {
                    droppedOut->push_back(std::move(retiredResources_.front().resource));
                } catch (...) {
                }
            }
            retiredResources_.pop_front();
        }
    } catch (...) {
        // If deque growth fails, drop the evicted resource safely.
        res.Reset();
        if (isTexture) {
            if (droppedTexBytesOut) {
                *droppedTexBytesOut += bytes;
            }
        } else {
            if (droppedBufBytesOut) {
                *droppedBufBytesOut += bytes;
            }
        }
    }
}

inline UINT64 ScarlettSrvBackingResolver::TrimUmaBuffersTo(UINT64 targetBytes) noexcept
{
    TextureEvictionFn evictionFn = nullptr;
    void* evictionCtx = nullptr;
    std::shared_ptr<ScarlettVramBudget> budget;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
    UINT64 evictedBytes = 0ull;
    UINT64 droppedTexBytes = 0ull;
    UINT64 droppedBufBytes = 0ull;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        evictionFn = textureEvictionFn_;
        evictionCtx = textureEvictionCtx_;
        budget = vramBudget_;
        while (!umaBufferLru_.empty() && umaUploadBytes_ > targetBytes) {
            const UmaBufferKey victimKey = umaBufferLru_.back();
            umaBufferLru_.pop_back();
            const auto vit = umaBuffers_.find(victimKey);
            if (vit != umaBuffers_.end()) {
                const UINT64 victimBytes = vit->second.bytes;
                umaUploadBytes_ = (umaUploadBytes_ >= victimBytes)
                    ? (umaUploadBytes_ - victimBytes)
                    : 0ull;
                evictedBytes += victimBytes;
                Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                umaBuffers_.erase(vit);
                if (victimRes) {
                    srv_backing::UmaUploadBufferDigestCache::Instance().Erase(victimRes.Get());
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(victimRes);
                        } catch (...) {
                        }
                    }
                    RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/false,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
            }
        }
        liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
        liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
    }
    if (evictionFn) {
        for (const auto& evictedRes : evictedKeepAlive) {
            if (evictedRes) {
                evictionFn(evictionCtx, evictedRes.Get());
            }
        }
    }
    evictedKeepAlive.clear();
    srv_backing::UmaUploadRecyclePool::Instance().ForgetDropped(droppedRetired);
    srv_backing::UmaUploadRecyclePool::Instance().TrimTo(
        this, targetBytes == 0ull ? 0ull : (targetBytes / 2ull));
    droppedRetired.clear();
    if (budget) {
        if (droppedTexBytes > 0ull) {
            budget->RecordSrvTextureFree(droppedTexBytes);
        }
        if (droppedBufBytes > 0ull) {
            budget->RecordStagingFree(droppedBufBytes);
        }
    }
    return evictedBytes;
}

inline HRESULT ScarlettSrvBackingResolver::GetOrCreateUploadBuffer(
    UINT64 titleAddr, UINT64 copyBytes,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    const UINT64 allocBytes = srv_backing::AlignUp256(copyBytes);
    if (allocBytes == 0ull || allocBytes > kMaxSingleUmaBufferBytes || allocBytes > kMaxTotalUmaBufferBytes) {
        return E_OUTOFMEMORY;
    }
    const UINT64 backingBytes = srv_backing::RoundUploadRecycleBucketBytes(allocBytes);
    const bool usePersistentPool = (backingBytes >= srv_backing::UmaUploadRecyclePool::kMinRecycleBytes);
    const UINT64 ownerEpoch = umaTextureResolverEpoch_.load(std::memory_order_acquire);

    const UmaBufferKey key{titleAddr, allocBytes};
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = umaBuffers_.find(key);
        if (it != umaBuffers_.end()) {
            if (it->second.lruIt != umaBufferLru_.begin()) {
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
            }
            buffer = it->second.resource;
        }
    }

    // Coherency check before allocating or overwriting: skip Map/memcpy/Unmap when cached
    // buffer bytes are unchanged. If cached bytes changed, allocate a fresh UPLOAD buffer
    // and retire the previous one so in-flight GPU draws never read torn or overwritten data.
    constexpr UINT64 kFullDigestMaxBytes = 256ull * 1024ull;
    const bool fullDigest = (copyBytes <= kFullDigestMaxBytes);
    uint64_t digestLo = 0ull;
    uint64_t digestHi = 0ull;
    const bool hasDigest = srv_backing::SafeHashUmaBytes128(
        titleAddr, copyBytes, fullDigest, digestLo, digestHi);
    auto& digestCache = srv_backing::UmaUploadBufferDigestCache::Instance();
    if (buffer && hasDigest &&
        digestCache.Matches(buffer.Get(), titleAddr, copyBytes, digestLo, digestHi)) {
        out = std::move(buffer);
        return S_OK;
    }

    auto& recyclePool = srv_backing::UmaUploadRecyclePool::Instance();

    const auto acquireOrCreateUploadResource = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& outRes,
                                                   std::byte*& outMapped) noexcept -> HRESULT {
        outRes.Reset();
        outMapped = nullptr;
        if (usePersistentPool &&
            recyclePool.Acquire(this, device_.Get(), ownerEpoch, backingBytes, outRes, outMapped) &&
            outRes && outMapped) {
            return S_OK;
        }
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                         D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, backingBytes, 1, 1, 1,
                                       DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                       D3D12_RESOURCE_FLAG_NONE};
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(created.GetAddressOf()));
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        if (usePersistentPool) {
            void* mappedRaw = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (SUCCEEDED(created->Map(0, &noRead, &mappedRaw)) && mappedRaw) {
                outMapped = static_cast<std::byte*>(mappedRaw);
                recyclePool.RegisterMapped(
                    this, device_.Get(), ownerEpoch, created.Get(), outMapped, backingBytes);
            }
        }
        outRes = std::move(created);
        return S_OK;
    };

    const auto copyIntoUploadResource = [&](ID3D12Resource& dstRes, std::byte* persistentMapped) noexcept {
        std::byte* dstBytes = persistentMapped;
        bool mappedLocally = false;
        if (!dstBytes) {
            void* mapped = nullptr;
            const D3D12_RANGE noRead{0, 0};
            if (FAILED(dstRes.Map(0, &noRead, &mapped)) || !mapped) {
                return;
            }
            dstBytes = static_cast<std::byte*>(mapped);
            mappedLocally = true;
        }
        if (srv_backing::SafeSehReadAddress(titleAddr, dstBytes, static_cast<size_t>(copyBytes))) {
            if (allocBytes > copyBytes) {
                std::memset(dstBytes + copyBytes, 0, static_cast<size_t>(allocBytes - copyBytes));
            }
        } else {
            UINT64 copied = 0ull;
            constexpr UINT64 kPageChunk = 4096ull;
            while (copied < copyBytes) {
                const UINT64 curAddr = titleAddr + copied;
                const UINT64 toPageEnd = kPageChunk - (curAddr & (kPageChunk - 1ull));
                const UINT64 chunk = (std::min)(copyBytes - copied, toPageEnd);
                if (!srv_backing::SafeSehReadAddress(curAddr, dstBytes + copied, static_cast<size_t>(chunk))) {
                    break;
                }
                copied += chunk;
            }
            if (copied < allocBytes) {
                std::memset(dstBytes + copied, 0, static_cast<size_t>(allocBytes - copied));
            }
        }
        if (mappedLocally) {
            const D3D12_RANGE written{0, static_cast<SIZE_T>(allocBytes)};
            dstRes.Unmap(0, &written);
        }
        srv_backing::ExclusiveSrwLockGuard writeGuard(digestCache.ShardLock(&dstRes));
        digestCache.UpdateLocked(&dstRes, titleAddr, copyBytes, hasDigest, digestLo, digestHi);
    };

    const auto recycleDroppedRetired = [&](std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& dropped) noexcept {
        for (auto& res : dropped) {
            if (res) {
                (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, res);
            }
        }
        dropped.clear();
    };

    if (buffer) {
        buffer.Reset();
        Microsoft::WRL::ComPtr<ID3D12Resource> fresh;
        std::byte* freshMapped = nullptr;
        const HRESULT hr = acquireOrCreateUploadResource(fresh, freshMapped);
        if (FAILED(hr) || !fresh) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        copyIntoUploadResource(*fresh.Get(), freshMapped);

        TextureEvictionFn evictionFn = nullptr;
        void* evictionCtx = nullptr;
        std::shared_ptr<ScarlettVramBudget> budget;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
        UINT64 droppedTexBytes = 0ull;
        UINT64 droppedBufBytes = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            evictionFn = textureEvictionFn_;
            evictionCtx = textureEvictionCtx_;
            budget = vramBudget_;
            const auto it = umaBuffers_.find(key);
            if (it != umaBuffers_.end()) {
                Microsoft::WRL::ComPtr<ID3D12Resource> oldRes = std::move(it->second.resource);
                const UINT64 oldBytes = it->second.bytes;
                it->second.resource = fresh;
                it->second.bytes = backingBytes;
                if (backingBytes >= oldBytes) {
                    umaUploadBytes_ += (backingBytes - oldBytes);
                } else {
                    umaUploadBytes_ = (umaUploadBytes_ >= (oldBytes - backingBytes))
                        ? (umaUploadBytes_ - (oldBytes - backingBytes))
                        : 0ull;
                }
                liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
                umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
                if (oldRes) {
                    digestCache.Erase(oldRes.Get());
                    if (evictionFn) {
                        try {
                            evictedKeepAlive.push_back(oldRes);
                        } catch (...) {
                        }
                    }
                    RetireResourceLocked(std::move(oldRes), oldBytes, /*isTexture=*/false,
                                         &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                }
                liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
            } else {
                try {
                    umaBufferLru_.push_front(key);
                    umaBuffers_.emplace(key, UmaBufferCacheNode{fresh, backingBytes, umaBufferLru_.begin()});
                    umaUploadBytes_ += backingBytes;
                } catch (...) {
                    if (!umaBufferLru_.empty() && !(umaBufferLru_.front() < key) && !(key < umaBufferLru_.front())) {
                        umaBufferLru_.pop_front();
                    }
                }
                liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
            }
        }
        if (evictionFn) {
            for (const auto& evictedRes : evictedKeepAlive) {
                if (evictedRes) {
                    evictionFn(evictionCtx, evictedRes.Get());
                }
            }
        }
        evictedKeepAlive.clear();
        recycleDroppedRetired(droppedRetired);
        if (budget) {
            budget->RecordStagingAlloc(backingBytes);
            if (droppedTexBytes > 0ull) {
                budget->RecordSrvTextureFree(droppedTexBytes);
            }
            if (droppedBufBytes > 0ull) {
                budget->RecordStagingFree(droppedBufBytes);
            }
        }
        out = std::move(fresh);
        return S_OK;
    }

    std::byte* createdMapped = nullptr;
    if (!buffer) {
        Microsoft::WRL::ComPtr<ID3D12Resource> created;
        const HRESULT hr = acquireOrCreateUploadResource(created, createdMapped);
        if (FAILED(hr) || !created) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        copyIntoUploadResource(*created.Get(), createdMapped);

        TextureEvictionFn evictionFn = nullptr;
        void* evictionCtx = nullptr;
        std::shared_ptr<ScarlettVramBudget> budget;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> evictedKeepAlive;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> droppedRetired;
        UINT64 droppedTexBytes = 0ull;
        UINT64 droppedBufBytes = 0ull;
        bool insertedNewBuffer = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> unusedCreated;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            evictionFn = textureEvictionFn_;
            evictionCtx = textureEvictionCtx_;
            budget = vramBudget_;
            const auto it = umaBuffers_.find(key);
            if (it != umaBuffers_.end()) {
                if (it->second.lruIt != umaBufferLru_.begin()) {
                    umaBufferLru_.splice(umaBufferLru_.begin(), umaBufferLru_, it->second.lruIt);
                }
                buffer = it->second.resource;
                unusedCreated = std::move(created);
            } else {
                // Tighten UMA buffer staging retention to 64 MiB under L0 staging pressure so
                // cached upload buffers shed promptly without thrashing.
                const bool stagingUnderPressure =
                    budget && (budget->StagingBytes() >= ScarlettVramBudget::kStagingTrimThresholdBytes);
                const UINT64 effectiveBufCap = stagingUnderPressure
                    ? (std::min)(kMaxTotalUmaBufferBytes, ScarlettVramBudget::kStagingTrimTargetBytes)
                    : kMaxTotalUmaBufferBytes;
                // Evict strictly against live umaUploadBytes_ (not retiredBufferBytes_) so
                // the 32 MiB retired ring does not shrink live cache capacity down to 96 MiB.
                while (!umaBufferLru_.empty() &&
                       umaUploadBytes_ + backingBytes > effectiveBufCap) {
                    const UmaBufferKey victimKey = umaBufferLru_.back();
                    umaBufferLru_.pop_back();
                    const auto vit = umaBuffers_.find(victimKey);
                    if (vit != umaBuffers_.end()) {
                        const UINT64 victimBytes = vit->second.bytes;
                        umaUploadBytes_ = (umaUploadBytes_ >= victimBytes)
                            ? (umaUploadBytes_ - victimBytes)
                            : 0ull;
                        Microsoft::WRL::ComPtr<ID3D12Resource> victimRes = std::move(vit->second.resource);
                        umaBuffers_.erase(vit);
                        if (victimRes) {
                            srv_backing::UmaUploadBufferDigestCache::Instance().Erase(victimRes.Get());
                            if (evictionFn) {
                                try {
                                    evictedKeepAlive.push_back(victimRes);
                                } catch (...) {
                                }
                            }
                            RetireResourceLocked(std::move(victimRes), victimBytes, /*isTexture=*/false,
                                                 &droppedRetired, &droppedTexBytes, &droppedBufBytes);
                        }
                    }
                }
                try {
                    umaBufferLru_.push_front(key);
                    umaBuffers_.emplace(key, UmaBufferCacheNode{created, backingBytes, umaBufferLru_.begin()});
                    umaUploadBytes_ += backingBytes;
                    insertedNewBuffer = true;
                } catch (...) {
                    if (!umaBufferLru_.empty() && !(umaBufferLru_.front() < key) && !(key < umaBufferLru_.front())) {
                        umaBufferLru_.pop_front();
                    }
                }
                liveUmaBufferBytes_.store(umaUploadBytes_, std::memory_order_relaxed);
                liveCommittedUmaTextureBytes_.store(umaTextureBytes_ + retiredTextureBytes_, std::memory_order_relaxed);
                buffer = std::move(created);
            }
        }
        if (unusedCreated) {
            digestCache.Erase(unusedCreated.Get());
            (void)recyclePool.TryRecycleOrForget(this, device_.Get(), ownerEpoch, unusedCreated);
            unusedCreated.Reset();
        }
        if (evictionFn) {
            for (const auto& evictedRes : evictedKeepAlive) {
                if (evictedRes) {
                    evictionFn(evictionCtx, evictedRes.Get());
                }
            }
        }
        evictedKeepAlive.clear();
        recycleDroppedRetired(droppedRetired);
        if (budget) {
            if (insertedNewBuffer) {
                budget->RecordStagingAlloc(backingBytes);
            }
            if (droppedTexBytes > 0ull) {
                budget->RecordSrvTextureFree(droppedTexBytes);
            }
            if (droppedBufBytes > 0ull) {
                budget->RecordStagingFree(droppedBufBytes);
            }
        }
    }

    out = std::move(buffer);
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::GetOrCreateFallbackBuffer(
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (ID3D12Resource* existing =
            std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).load(std::memory_order_acquire)) {
        out = existing;
        return S_OK;
    }
    // Create and zero-initialize the fallback upload buffer OUTSIDE mutex_.
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kFallbackBufferBytes, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    const HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(created.GetAddressOf()));
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (SUCCEEDED(created->Map(0, &noRead, &mapped)) && mapped) {
        std::memset(mapped, 0, static_cast<size_t>(kFallbackBufferBytes));
        const D3D12_RANGE written{0, static_cast<SIZE_T>(kFallbackBufferBytes)};
        created->Unmap(0, &written);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!fallbackBuffer_) {
            std::atomic_ref<ID3D12Resource*>(*fallbackBuffer_.GetAddressOf()).store(
                created.Detach(), std::memory_order_release);
        }
        out = fallbackBuffer_;
    }
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::CreateZeroVramTagBuffer(
    UINT64 byteSize,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    bool& outReserved) noexcept
{
    out.Reset();
    outReserved = false;
    if (!device_ || byteSize == 0ull) {
        return E_INVALIDARG;
    }
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, byteSize, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_NONE};
    // Tag buffers are never read by the GPU (used solely for unique SRV FirstElement tags).
    // A reserved buffer with 0 mapped tiles consumes 0 bytes of physical L1 VRAM or L0 RAM.
    HRESULT hr = device_->CreateReservedResource(
        &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    if (SUCCEEDED(hr) && out) {
        outReserved = true;
        return S_OK;
    }

    // Fallback for adapters without tiled/reserved buffer support: prefer L0 custom, then DEFAULT.
    out.Reset();
    const D3D12_HEAP_PROPERTIES l0Heap{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE,
                                       D3D12_MEMORY_POOL_L0, 1u, 1u};
    hr = device_->CreateCommittedResource(
        &l0Heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    if (SUCCEEDED(hr) && out) {
        return S_OK;
    }

    out.Reset();
    const D3D12_HEAP_PROPERTIES defaultHeap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                            D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    hr = device_->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(out.GetAddressOf()));
    if (SUCCEEDED(hr) && out) {
        return S_OK;
    }
    out.Reset();
    return FAILED(hr) ? hr : E_FAIL;
}

inline HRESULT ScarlettSrvBackingResolver::EnsureTagBufferLocked() noexcept
{
    if (tagBuffer_) {
        return S_OK;
    }
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    bool reserved = false;
    const HRESULT hr = CreateZeroVramTagBuffer(kTagBufferBytes, created, reserved);
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    tagBufferReserved_ = reserved;
    srv_backing::g_tagBufCreationEpoch.fetch_add(1ull, std::memory_order_release);
    std::atomic_ref<ID3D12Resource*>(*tagBuffer_.GetAddressOf()).store(
        created.Detach(), std::memory_order_release);
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::GetOrCreateTagBuffer(
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (ID3D12Resource* existing =
            std::atomic_ref<ID3D12Resource*>(*tagBuffer_.GetAddressOf()).load(std::memory_order_acquire)) {
        out = existing;
        return S_OK;
    }
    // Create reserved tag buffer OUTSIDE mutex_ and double-check publish under lock.
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    bool reserved = false;
    const HRESULT hr = CreateZeroVramTagBuffer(kTagBufferBytes, created, reserved);
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!tagBuffer_) {
            tagBufferReserved_ = reserved;
            srv_backing::g_tagBufCreationEpoch.fetch_add(1ull, std::memory_order_release);
            std::atomic_ref<ID3D12Resource*>(*tagBuffer_.GetAddressOf()).store(
                created.Detach(), std::memory_order_release);
        }
        out = tagBuffer_;
    }
    return S_OK;
}

inline uint32_t ScarlettSrvBackingResolver::GetOrAssignTagBufId(const TagBufKey& key) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = tagBufIds_.find(key);
    if (it != tagBufIds_.end()) {
        return it->second;
    }
    uint32_t id = nextTagBufId_++;
    if (id == 0u) {
        id = nextTagBufId_++;
    }
    try {
        while (tagBufIds_.size() >= kMaxTagBufEntries && !tagBufOrder_.empty()) {
            tagBufIds_.erase(tagBufOrder_.front());
            tagBufOrder_.pop_front();
        }
        const auto [insertedIt, inserted] = tagBufIds_.emplace(key, id);
        if (inserted) {
            try {
                tagBufOrder_.push_back(key);
            } catch (...) {
                tagBufIds_.erase(insertedIt);
            }
        }
    } catch (...) {
    }
    return id;
}

inline HRESULT ScarlettSrvBackingResolver::GetOrCreateDeferredTexTagBuffer(
    Microsoft::WRL::ComPtr<ID3D12Resource>& out) noexcept
{
    out.Reset();
    if (ID3D12Resource* existing =
            std::atomic_ref<ID3D12Resource*>(*deferredTexTagBuffer_.GetAddressOf())
                .load(std::memory_order_acquire)) {
        out = existing;
        return S_OK;
    }
    // Create reserved deferred-texture tag buffer OUTSIDE mutex_ and double-check publish.
    Microsoft::WRL::ComPtr<ID3D12Resource> created;
    bool reserved = false;
    const HRESULT hr = CreateZeroVramTagBuffer(kDeferredTexTagBufferBytes, created, reserved);
    if (FAILED(hr) || !created) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!deferredTexTagBuffer_) {
            deferredTexTagBufferReserved_ = reserved;
            srv_backing::g_deferredTexTagCreationEpoch.fetch_add(1ull, std::memory_order_release);
            std::atomic_ref<ID3D12Resource*>(*deferredTexTagBuffer_.GetAddressOf()).store(
                created.Detach(), std::memory_order_release);
        }
        out = deferredTexTagBuffer_;
    }
    return S_OK;
}

inline uint32_t ScarlettSrvBackingResolver::GetOrAssignDeferredTexTagId(const DeferredTexTagKey& key) noexcept
{
    static srv_backing::ShardedTagLookupCache<DeferredTexTagKey, DeferredTexTagKeyHash> s_deferredTexShards;
    const size_t keyHash = DeferredTexTagKeyHash{}(key);
    ID3D12Resource* curTagBuf =
        std::atomic_ref<ID3D12Resource*>(*deferredTexTagBuffer_.GetAddressOf())
            .load(std::memory_order_acquire);
    uint64_t curEpoch = srv_backing::g_deferredTexTagCreationEpoch.load(std::memory_order_acquire);
    uint32_t cachedId = 0u;
    if (curTagBuf && s_deferredTexShards.Lookup(this, curTagBuf, curEpoch, key, keyHash, cachedId)) {
        return cachedId;
    }

    uint32_t id = 0u;
    std::vector<DeferredTexTagKey> evictedKeys;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        curTagBuf = deferredTexTagBuffer_.Get();
        curEpoch = srv_backing::g_deferredTexTagCreationEpoch.load(std::memory_order_acquire);
        const auto it = deferredTexTagIds_.find(key);
        if (it != deferredTexTagIds_.end()) {
            id = it->second;
        } else {
            id = nextDeferredTexTagId_++;
            if (id == 0u) {
                id = nextDeferredTexTagId_++;
            }
            try {
                while (deferredTexTagIds_.size() >= kMaxDeferredTexTagEntries && !deferredTexTagOrder_.empty()) {
                    const DeferredTexTagKey evicted = deferredTexTagOrder_.front();
                    deferredTexTagIds_.erase(evicted);
                    deferredTexTagOrder_.pop_front();
                    evictedKeys.push_back(evicted);
                }
                const auto [insertedIt, inserted] = deferredTexTagIds_.emplace(key, id);
                if (inserted) {
                    try {
                        deferredTexTagOrder_.push_back(key);
                    } catch (...) {
                        deferredTexTagIds_.erase(insertedIt);
                    }
                }
            } catch (...) {
            }
        }
    }
    if (curTagBuf) {
        for (const auto& evicted : evictedKeys) {
            s_deferredTexShards.EraseIfMatch(
                this, curTagBuf, curEpoch, evicted, DeferredTexTagKeyHash{}(evicted));
        }
        s_deferredTexShards.Insert(this, curTagBuf, curEpoch, key, keyHash, id);
    }
    return id;
}

inline HRESULT ScarlettSrvBackingResolver::GetOrCreatePlaceholderTexture(
    D3D12_RESOURCE_DIMENSION dim, DXGI_FORMAT fmt, UINT arraySlices,
    Microsoft::WRL::ComPtr<ID3D12Resource>& out,
    DXGI_FORMAT& actualFmt) noexcept
{
    out.Reset();
    actualFmt = fmt;
    if (!SupportsTextureSrv(dim, actualFmt)) {
        actualFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    DXGI_FORMAT createFmt = srv_backing::ResolvePlaceholderCreateFormat(dim, actualFmt);
    const UINT slices = (dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : (std::max)(1u, (std::min)(arraySlices, kMaxPlaceholderArraySlices));
    const PlaceholderKey key{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    auto shardIndexFor = [](const PlaceholderKey& k) noexcept -> size_t {
        UINT64 h = static_cast<UINT64>(k.format) * 0x9E3779B185EBCA87ull ^
                   (static_cast<UINT64>(k.dimension) << 32u) ^
                   (static_cast<UINT64>(k.arraySlices) * 0xC2B2AE3D27D4EB4Full);
        h ^= h >> 33u;
        return static_cast<size_t>(h) & (srv_backing::kPlaceholderShardCount - 1u);
    };

    {
        auto& shard = placeholderShards_[shardIndexFor(key)];
        srv_backing::SharedSrwLockGuard lock(shard.lock);
        const auto it = shard.entries.find(key);
        if (it != shard.entries.end()) {
            out = it->second;
            return S_OK;
        }
    }

    // Create placeholder texture OUTSIDE mutex_ so concurrent worker threads never stall.
    const bool isBc = srv_backing::IsBlockCompressedFormat(createFmt);
    const bool isDepthTypeless = (createFmt == DXGI_FORMAT_R24G8_TYPELESS ||
                                  createFmt == DXGI_FORMAT_R32G8X24_TYPELESS);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = dim;
    desc.Alignment = 0;
    desc.Width = isBc ? 4ull : 1ull;
    desc.Height = (dim == D3D12_RESOURCE_DIMENSION_TEXTURE1D) ? 1u : (isBc ? 4u : 1u);
    desc.DepthOrArraySize = static_cast<UINT16>(slices);
    desc.MipLevels = 1;
    desc.Format = createFmt;
    desc.SampleDesc = {1u, 0u};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = isDepthTypeless ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;

    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    Microsoft::WRL::ComPtr<ID3D12Resource> tex;
    HRESULT hr = device_->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(tex.GetAddressOf()));
    if (FAILED(hr) && createFmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
        actualFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        createFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.Format = createFmt;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        desc.Width = 1ull;
        desc.Height = 1u;
        hr = device_->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(tex.GetAddressOf()));
    }
    if (FAILED(hr) || !tex) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    const PlaceholderKey finalKey{static_cast<UINT>(dim), static_cast<UINT>(createFmt), slices};
    {
        auto& shard = placeholderShards_[shardIndexFor(finalKey)];
        srv_backing::ExclusiveSrwLockGuard lock(shard.lock);
        const auto it = shard.entries.find(finalKey);
        if (it != shard.entries.end()) {
            out = it->second;
        } else {
            try {
                shard.entries.emplace(finalKey, tex);
            } catch (...) {
                // Even on cache insert OOM, return the created resource cleanly.
            }
            out = std::move(tex);
        }
    }
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::EnsureDefaultUploadPipelineLocked() noexcept
{
    if (uploadQueue_ && uploadAlloc_ && uploadList_ && uploadFence_ && uploadFenceEvent_) {
        return S_OK;
    }
    if (!uploadQueue_) {
        const D3D12_COMMAND_QUEUE_DESC qd{
            D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        const HRESULT hr = device_->CreateCommandQueue(&qd, IID_PPV_ARGS(uploadQueue_.GetAddressOf()));
        if (FAILED(hr) || !uploadQueue_) {
            return FAILED(hr) ? hr : E_FAIL;
        }
    }
    if (!uploadAlloc_) {
        const HRESULT hr = device_->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(uploadAlloc_.GetAddressOf()));
        if (FAILED(hr) || !uploadAlloc_) {
            return FAILED(hr) ? hr : E_FAIL;
        }
    }
    if (!uploadList_) {
        const HRESULT hr = device_->CreateCommandList(
            0u, D3D12_COMMAND_LIST_TYPE_DIRECT, uploadAlloc_.Get(), nullptr,
            IID_PPV_ARGS(uploadList_.GetAddressOf()));
        if (FAILED(hr) || !uploadList_) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        const HRESULT closeHr = uploadList_->Close();
        if (FAILED(closeHr)) {
            uploadList_.Reset();
            return closeHr;
        }
    }
    if (!uploadFence_) {
        const HRESULT hr = device_->CreateFence(
            0ull, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(uploadFence_.GetAddressOf()));
        if (FAILED(hr) || !uploadFence_) {
            return FAILED(hr) ? hr : E_FAIL;
        }
        uploadFenceValue_ = 0ull;
    }
    if (!uploadFenceEvent_) {
        uploadFenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!uploadFenceEvent_) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    return S_OK;
}

inline HRESULT ScarlettSrvBackingResolver::DefaultUploadTexture(
    ID3D12Resource& destTexture, const srv_backing::TextureLayout& layout,
    UINT64 titleAddr) noexcept
{
    std::vector<std::byte> cpuBytes;
    if (!srv_backing::ReadUmaMemorySafe(titleAddr, layout.totalBytes, cpuBytes)) {
        return E_NOINTERFACE;
    }

    const D3D12_RESOURCE_DESC dstDesc = destTexture.GetDesc();
    const UINT mips = dstDesc.MipLevels ? static_cast<UINT>(dstDesc.MipLevels) : 1u;
    const UINT arraySlices = (dstDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        ? 1u
        : static_cast<UINT>(dstDesc.DepthOrArraySize);
    const UINT numSubresources = mips * arraySlices;
    if (!numSubresources || mips > layout.mipLevels || arraySlices > layout.slices) {
        return E_INVALIDARG;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> numRows;
    std::vector<UINT64> rowSizeInBytes;
    try {
        footprints.resize(numSubresources);
        numRows.resize(numSubresources);
        rowSizeInBytes.resize(numSubresources);
    } catch (...) {
        return E_OUTOFMEMORY;
    }

    UINT64 totalUploadBytes = 0ull;
    device_->GetCopyableFootprints(&dstDesc, 0u, numSubresources, 0ull,
                                   footprints.data(), numRows.data(), rowSizeInBytes.data(), &totalUploadBytes);
    if (!totalUploadBytes || totalUploadBytes == UINT64_MAX ||
        totalUploadBytes > kMaxSingleUmaTextureBytes * 2ull) {
        return E_OUTOFMEMORY;
    }

    const D3D12_HEAP_PROPERTIES uploadHeap{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                           D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC uploadDesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, totalUploadBytes, 1, 1, 1,
                                         DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                         D3D12_RESOURCE_FLAG_NONE};
    struct StagingBudgetGuard {
        std::shared_ptr<ScarlettVramBudget> budget;
        UINT64 bytes = 0ull;
        ~StagingBudgetGuard() noexcept
        {
            if (budget && bytes > 0ull) {
                budget->RecordStagingFree(bytes);
            }
        }
    } stagingGuard;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    HRESULT hr = device_->CreateCommittedResource(
        &uploadHeap, D3D12_HEAP_FLAG_NONE, &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(staging.GetAddressOf()));
    if (FAILED(hr) || !staging) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stagingGuard.budget = vramBudget_;
    }
    if (stagingGuard.budget) {
        stagingGuard.bytes = totalUploadBytes;
        stagingGuard.budget->RecordStagingAlloc(totalUploadBytes);
    }

    void* mappedRaw = nullptr;
    const D3D12_RANGE noRead{0, 0};
    hr = staging->Map(0u, &noRead, &mappedRaw);
    if (FAILED(hr) || !mappedRaw) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    auto* mapped = static_cast<std::byte*>(mappedRaw);
    std::memset(mapped, 0, static_cast<size_t>(totalUploadBytes));

    const bool expandB4G4R4A4 =
        (layout.format.bytes == 2u && layout.format.texels == 1u &&
         (dstDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
          dstDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
          dstDesc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS));
    std::vector<std::byte> b4Scratch;
    for (UINT slice = 0u; slice < arraySlices; ++slice) {
        for (UINT mip = 0u; mip < mips; ++mip) {
            const UINT sub = slice * mips + mip;
            const auto& fp = footprints[sub];
            if (fp.Offset >= totalUploadBytes) {
                continue;
            }
            const size_t dstRowPitch = static_cast<size_t>(fp.Footprint.RowPitch);
            const size_t dstSlicePitch = dstRowPitch * static_cast<size_t>(numRows[sub]);
            const size_t dstCap = static_cast<size_t>(totalUploadBytes - fp.Offset);
            if (!expandB4G4R4A4) {
                srv_backing::DetileSubresource(layout, slice, mip, cpuBytes.data(), cpuBytes.size(),
                                               mapped + fp.Offset, dstCap, dstRowPitch, dstSlicePitch,
                                               numRows[sub], fp.Footprint.Depth, static_cast<size_t>(rowSizeInBytes[sub]));
            } else {
                const auto& mipInfo = layout.mips[mip];
                const size_t srcRowBytes = static_cast<size_t>(mipInfo.widthElements) * 2u;
                const size_t srcSliceBytes = srcRowBytes * static_cast<size_t>(mipInfo.heightElements);
                const size_t srcTotal = srcSliceBytes * static_cast<size_t>(mipInfo.realDepth);
                try {
                    b4Scratch.assign(srcTotal, std::byte{0});
                } catch (...) {
                    staging->Unmap(0u, &noRead);
                    return E_OUTOFMEMORY;
                }
                srv_backing::DetileSubresource(layout, slice, mip, cpuBytes.data(), cpuBytes.size(),
                                               b4Scratch.data(), b4Scratch.size(), srcRowBytes, srcSliceBytes,
                                               mipInfo.heightElements, mipInfo.realDepth, srcRowBytes);
                const UINT copyDepth = (std::min)(mipInfo.realDepth, fp.Footprint.Depth);
                const UINT copyRows = (std::min)(mipInfo.heightElements, numRows[sub]);
                const UINT copyWidth = (std::min)(mipInfo.widthElements, static_cast<UINT>(rowSizeInBytes[sub] / 4u));
                for (UINT z = 0u; z < copyDepth; ++z) {
                    for (UINT y = 0u; y < copyRows; ++y) {
                        const std::byte* srcRow = b4Scratch.data() + static_cast<size_t>(z) * srcSliceBytes + static_cast<size_t>(y) * srcRowBytes;
                        std::byte* dstRow = mapped + fp.Offset + static_cast<size_t>(z) * dstSlicePitch + static_cast<size_t>(y) * dstRowPitch;
                        for (UINT x = 0u; x < copyWidth; ++x) {
                            uint16_t packed = 0u;
                            std::memcpy(&packed, srcRow + static_cast<size_t>(x) * 2u, sizeof(packed));
                            ConvertB4G4R4A4ToR8G8B8A8(packed, dstRow + static_cast<size_t>(x) * 4u);
                        }
                    }
                }
            }
        }
    }
    const D3D12_RANGE written{0, static_cast<SIZE_T>(totalUploadBytes)};
    staging->Unmap(0u, &written);

    std::lock_guard<std::mutex> uploadLock(uploadMutex_);
    hr = EnsureDefaultUploadPipelineLocked();
    if (FAILED(hr)) {
        return hr;
    }

    hr = uploadAlloc_->Reset();
    if (FAILED(hr)) {
        return hr;
    }
    hr = uploadList_->Reset(uploadAlloc_.Get(), nullptr);
    if (FAILED(hr)) {
        return hr;
    }

    D3D12_RESOURCE_BARRIER toCopyDest{};
    toCopyDest.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCopyDest.Transition.pResource = &destTexture;
    toCopyDest.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toCopyDest.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    toCopyDest.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    uploadList_->ResourceBarrier(1u, &toCopyDest);

    for (UINT sub = 0u; sub < numSubresources; ++sub) {
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = &destTexture;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = sub;

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = staging.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = footprints[sub];

        uploadList_->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
    }

    D3D12_RESOURCE_BARRIER toCommon{};
    toCommon.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toCommon.Transition.pResource = &destTexture;
    toCommon.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    toCommon.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    toCommon.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    uploadList_->ResourceBarrier(1u, &toCommon);

    hr = uploadList_->Close();
    if (FAILED(hr)) {
        uploadList_.Reset();
        uploadAlloc_.Reset();
        return hr;
    }

    ID3D12CommandList* lists[] = {uploadList_.Get()};
    uploadQueue_->ExecuteCommandLists(1u, lists);
    const UINT64 fenceVal = ++uploadFenceValue_;
    hr = uploadQueue_->Signal(uploadFence_.Get(), fenceVal);
    if (SUCCEEDED(hr) && uploadFence_->GetCompletedValue() < fenceVal) {
        hr = uploadFence_->SetEventOnCompletion(fenceVal, uploadFenceEvent_);
        if (SUCCEEDED(hr) && WaitForSingleObject(uploadFenceEvent_, INFINITE) != WAIT_OBJECT_0) {
            hr = HRESULT_FROM_WIN32(GetLastError());
        }
        if (FAILED(hr) || uploadFence_->GetCompletedValue() < fenceVal) {
            hr = uploadFence_->SetEventOnCompletion(fenceVal, nullptr);
        }
    }
    if (SUCCEEDED(hr) && uploadFence_->GetCompletedValue() == UINT64_MAX) {
        hr = DXGI_ERROR_DEVICE_REMOVED;
    }
    return SUCCEEDED(hr) ? S_OK : hr;
}

} // namespace pc_compat
#endif
