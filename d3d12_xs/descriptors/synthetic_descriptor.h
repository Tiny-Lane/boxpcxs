#pragma once

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace pc_compat {

namespace synthetic_descriptor {

inline constexpr uint64_t kMagicLo = 0x58534353594E5448ull;
inline constexpr uint64_t kMagicHi = 0xD312534341524C54ull;
inline constexpr UINT kMinSyntheticBytes = 24u;

inline constexpr uint8_t kKindBufferSrv = 1u;
inline constexpr uint8_t kKindDeferredTexSrv = 2u;
inline constexpr uint8_t kKindLazyUav = 3u;

inline std::atomic<uint64_t> g_nextSyntheticTokenId{1ull};

inline uint64_t AllocateSyntheticTokenId() noexcept
{
    uint64_t id = g_nextSyntheticTokenId.fetch_add(1ull, std::memory_order_relaxed);
    if (id == 0ull) {
        id = g_nextSyntheticTokenId.fetch_add(1ull, std::memory_order_relaxed);
    }
    return id;
}

inline void BuildTokenBytes(void* outBytes, UINT byteCount, uint8_t kind, uint64_t tokenId) noexcept
{
    if (!outBytes || byteCount == 0u) {
        return;
    }
    std::memset(outBytes, 0, byteCount);
    const uint64_t words[4] = {
        (kMagicLo & 0x00FFFFFFFFFFFFFFull) | (static_cast<uint64_t>(kind) << 56u),
        tokenId,
        kMagicHi ^ (tokenId * 0x9E3779B97F4A7C15ull),
        (static_cast<uint64_t>(kind) << 56u) | (tokenId ^ 0xA5A55A5AF00DF00Dull),
    };
    const size_t copyLen = (std::min)(static_cast<size_t>(byteCount), sizeof(words));
    std::memcpy(outBytes, words, copyLen);
}

inline uint8_t GetSyntheticKind(const void* bytes, UINT byteCount) noexcept
{
    if (!bytes || byteCount < kMinSyntheticBytes) {
        return 0u;
    }
    uint64_t words[3]{};
    std::memcpy(words, bytes, sizeof(words));
    if ((words[0] & 0x00FFFFFFFFFFFFFFull) != (kMagicLo & 0x00FFFFFFFFFFFFFFull)) {
        return 0u;
    }
    const uint8_t kind = static_cast<uint8_t>(words[0] >> 56u);
    if (kind == 0u || kind > 15u) {
        return 0u;
    }
    const uint64_t tokenId = words[1];
    if (tokenId == 0ull) {
        return 0u;
    }
    if (words[2] != (kMagicHi ^ (tokenId * 0x9E3779B97F4A7C15ull))) {
        return 0u;
    }
    return kind;
}

inline bool IsSyntheticTokenBytes(const void* bytes, UINT byteCount) noexcept
{
    return GetSyntheticKind(bytes, byteCount) != 0u;
}

} // namespace synthetic_descriptor

} // namespace pc_compat
