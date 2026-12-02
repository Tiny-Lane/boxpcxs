#pragma once

#ifndef PC_COMPAT_SCARLETT_SRV_BACKING_CLASS_DEFINED
#include "../scarlett_srv_backing.h"
#else

#include <immintrin.h>
#include <intrin.h>

namespace pc_compat {

namespace srv_backing {

inline std::atomic<uint64_t> g_cbvRingCreationEpoch{1ull};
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

inline void HashUmaRangeUnchecked(
    const std::byte* p, UINT64 len,
    uint64_t& a0, uint64_t& a1, uint64_t& a2, uint64_t& a3) noexcept
{
    constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;
    UINT64 i = 0ull;
#if defined(_M_X64) || defined(__x86_64__)
    if (len >= 64ull && uma_upload_detail::HasSse41StreamingLoad()) {
        if ((reinterpret_cast<uintptr_t>(p) & 15u) == 0u) {
            while (i + 64ull <= len) {
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i + 16u)));
                const __m128i v2 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i + 32u)));
                const __m128i v3 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i + 48u)));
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
                i += 64ull;
            }
            if (i + 32ull <= len) {
                const __m128i v0 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i)));
                const __m128i v1 = _mm_stream_load_si128(
                    reinterpret_cast<__m128i*>(const_cast<std::byte*>(p + i + 16u)));
                HashLaneStep4(
                    static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                    static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                    static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                    static_cast<uint64_t>(_mm_extract_epi64(v1, 1)),
                    a0, a1, a2, a3);
                i += 32ull;
            }
        } else {
            alignas(64) std::byte chunk[512];
            while (i + 32ull <= len) {
                const size_t chunkBytes =
                    (std::min)(sizeof(chunk), static_cast<size_t>((len - i) & ~UINT64{31ull}));
                uma_upload_detail::StreamCopyUmaUnchecked(chunk, p + i, chunkBytes);
                for (size_t c = 0u; c < chunkBytes; c += 32u) {
                    uint64_t w0 = 0ull, w1 = 0ull, w2 = 0ull, w3 = 0ull;
                    std::memcpy(&w0, chunk + c, 8u);
                    std::memcpy(&w1, chunk + c + 8u, 8u);
                    std::memcpy(&w2, chunk + c + 16u, 8u);
                    std::memcpy(&w3, chunk + c + 24u, 8u);
                    HashLaneStep4(w0, w1, w2, w3, a0, a1, a2, a3);
                }
                i += chunkBytes;
            }
        }
    }
#endif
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
        HashUmaRangeUnchecked(src, static_cast<UINT64>(len), a0, a1, a2, a3);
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
    const bool srcAligned16 = ((reinterpret_cast<uintptr_t>(src) & 15u) == 0u);
    const bool canStreamLoad = srcAligned16 && uma_upload_detail::HasSse41StreamingLoad();
    if (canStreamLoad) {
        // Single-read MOVNTDQA WC bursts into dst + register-extracted 64-bit lane hashing
        // (never reads PAGE_WRITECOMBINE source memory twice).
        while (i + 64u <= len) {
            const __m128i v0 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i)));
            const __m128i v1 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i + 16u)));
            const __m128i v2 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i + 32u)));
            const __m128i v3 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i + 48u)));
            if (dstAligned16) {
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), v0);
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 32u), v2);
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 48u), v3);
            } else {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), v0);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 32u), v2);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 48u), v3);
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
            i += 64u;
        }
        if (i + 32u <= len) {
            const __m128i v0 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i)));
            const __m128i v1 = _mm_stream_load_si128(
                reinterpret_cast<__m128i*>(const_cast<std::byte*>(src + i + 16u)));
            if (dstAligned16) {
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), v0);
                _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
            } else {
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), v0);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
            }
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                static_cast<uint64_t>(_mm_extract_epi64(v0, 1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                static_cast<uint64_t>(_mm_extract_epi64(v1, 1)),
                a0, a1, a2, a3);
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
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v0, 8))),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v1, 8))),
                a0, a1, a2, a3);
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v2)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v2, 8))),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v3)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v3, 8))),
                a0, a1, a2, a3);
            i += 64u;
        }
        if (i + 32u <= len) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16u));
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i), v0);
            _mm_store_si128(reinterpret_cast<__m128i*>(dst + i + 16u), v1);
            HashLaneStep4(
                static_cast<uint64_t>(_mm_cvtsi128_si64(v0)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v0, 8))),
                static_cast<uint64_t>(_mm_cvtsi128_si64(v1)),
                static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v1, 8))),
                a0, a1, a2, a3);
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
        uma_upload_detail::StreamCopyUmaUnchecked(dst, src, static_cast<SIZE_T>(len));
        if (alignedLen > len) {
            std::memset(dst + len, 0, static_cast<size_t>(alignedLen - len));
        }
        ok = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    (void)useAvx2;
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
            uint64_t a0 = 0xCBF29CE484222325ull ^ static_cast<uint64_t>(len);
            uint64_t a1 = 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(len) * kP0);
            uint64_t a2 = 0xBF58476D1CE4E5B9ull ^ (static_cast<uint64_t>(len) * kP1);
            uint64_t a3 = 0x94D049BB133111EBull ^ (static_cast<uint64_t>(len) * kP2);
            HashUmaRangeUnchecked(src, static_cast<UINT64>(len), a0, a1, a2, a3);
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
