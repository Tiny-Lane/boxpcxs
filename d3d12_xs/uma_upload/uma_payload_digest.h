#pragma once

#include "uma_subresource_transfer.h"
#include <algorithm>
#include <bit>
#include <limits>

namespace pc_compat::uma_upload_detail {

// Strictly FULL 128-bit payload hash accumulator (NEVER sparse/sampled).
// Processes every single byte in [data, data + len) using 4 parallel 64-bit lanes.
struct FullDigest128State {
    static constexpr uint64_t kP0 = 0x9E3779B185EBCA87ull;
    static constexpr uint64_t kP1 = 0xC2B2AE3D27D4EB4Full;
    static constexpr uint64_t kP2 = 0x165667B19E3779F9ull;
    static constexpr uint64_t kP3 = 0x85EBCA77C2B2AE63ull;

    uint64_t a0 = 0xCBF29CE484222325ull;
    uint64_t a1 = 0x9E3779B97F4A7C15ull;
    uint64_t a2 = 0xBF58476D1CE4E5B9ull;
    uint64_t a3 = 0x94D049BB133111EBull;
    UINT64 totalBytes = 0ull;
    uint64_t nonZeroOr = 0ull;
    std::byte pending[32]{};
    size_t pendingBytes = 0u;

    void Init(UINT64 expectedTotalBytes) noexcept
    {
        totalBytes = 0ull;
        nonZeroOr = 0ull;
        pendingBytes = 0u;
        a0 = 0xCBF29CE484222325ull ^ expectedTotalBytes;
        a1 = 0x9E3779B97F4A7C15ull ^ (expectedTotalBytes * kP0);
        a2 = 0xBF58476D1CE4E5B9ull ^ (expectedTotalBytes * kP1);
        a3 = 0x94D049BB133111EBull ^ (expectedTotalBytes * kP2);
    }

    void UpdateUnchecked(const std::byte* data, UINT64 len) noexcept
    {
        if (!data || len == 0ull) {
            return;
        }
        totalBytes += len;
        if (pendingBytes) {
            const size_t take = static_cast<size_t>((std::min)(len, UINT64(32u - pendingBytes)));
            std::memcpy(pending + pendingBytes, data, take);
            pendingBytes += take;
            data += take;
            len -= take;
            if (pendingBytes != 32u) return;
            MixBlocks(pending, 32u);
            pendingBytes = 0u;
        }
        const UINT64 fullBytes = len & ~31ull;
        MixBlocks(data, fullBytes);
        pendingBytes = static_cast<size_t>(len - fullBytes);
        if (pendingBytes) std::memcpy(pending, data + fullBytes, pendingBytes);
    }

private:
    void MixBlocks(const std::byte* data, UINT64 len) noexcept
    {
        UINT64 offset = 0ull;
        while (offset < len) {
            uint64_t v0 = 0ull;
            uint64_t v1 = 0ull;
            uint64_t v2 = 0ull;
            uint64_t v3 = 0ull;
            std::memcpy(&v0, data + offset, sizeof(v0));
            std::memcpy(&v1, data + offset + 8ull, sizeof(v1));
            std::memcpy(&v2, data + offset + 16ull, sizeof(v2));
            std::memcpy(&v3, data + offset + 24ull, sizeof(v3));
            nonZeroOr |= (v0 | v1 | v2 | v3);
            a0 = std::rotl(a0 + v0 * kP0, 31) * kP1;
            a1 = std::rotl(a1 + v1 * kP1, 29) * kP2;
            a2 = std::rotl(a2 + v2 * kP2, 27) * kP3;
            a3 = std::rotl(a3 + v3 * kP3, 25) * kP0;
            offset += 32ull;
        }
    }

    void MixTail() noexcept
    {
        const auto* data = pending;
        const UINT64 len = pendingBytes;
        UINT64 offset = 0ull;
        while (offset + 8ull <= len) {
            uint64_t v = 0ull;
            std::memcpy(&v, data + offset, sizeof(v));
            nonZeroOr |= v;
            a0 = std::rotl(a0 ^ (v * kP0), 27) * kP1;
            a1 = std::rotl(a1 + (v ^ kP2), 31) * kP3;
            offset += 8ull;
        }
        if (offset < len) {
            uint64_t tail = 0ull;
            const UINT64 rem = len - offset;
            std::memcpy(&tail, data + offset, static_cast<size_t>(rem));
            nonZeroOr |= tail;
            tail ^= (rem << 56u);
            a2 = std::rotl(a2 ^ (tail * kP1), 23) * kP2;
            a3 = std::rotl(a3 + tail, 25) * kP3;
        }
    }

public:
    bool HasNonZero() const noexcept
    {
        if (nonZeroOr) return true;
        for (size_t i = 0u; i < pendingBytes; ++i)
            if (pending[i] != std::byte{0}) return true;
        return false;
    }

    void Finalize(uint64_t& outLo, uint64_t& outHi) const noexcept
    {
        auto final = *this;
        final.MixTail();
        uint64_t h0 = final.a0 ^ std::rotl(final.a2, 35) ^ (totalBytes * kP0);
        uint64_t h1 = final.a1 ^ std::rotl(final.a3, 33) ^ (totalBytes * kP1);
        h0 ^= h0 >> 33u;
        h0 *= 0xFF51AFD7ED558CCDull;
        h0 ^= h0 >> 33u;
        h1 ^= h1 >> 30u;
        h1 *= 0xBF58476D1CE4E5B9ull;
        h1 ^= h1 >> 27u;
        outLo = h0 ^ (h1 >> 17u);
        outHi = h1 ^ (h0 << 13u);
    }
};

inline __declspec(noinline) bool UpdateFullDigestFromUmaGuarded(
    UINT64 cpuAddr,
    UINT64 byteCount,
    FullDigest128State& state) noexcept
{
    if (cpuAddr < 0x10000ull || byteCount == 0ull) {
        return false;
    }
    const UINT64 maxAddr = static_cast<UINT64>((std::numeric_limits<uintptr_t>::max)());
    if (cpuAddr > maxAddr || byteCount - 1ull > maxAddr - cpuAddr) {
        return false;
    }
    const auto* src = reinterpret_cast<const std::byte*>(static_cast<uintptr_t>(cpuAddr));
    __try {
        state.UpdateUnchecked(src, byteCount);
    } __except (FilterUmaAccessException(GetExceptionCode())) {
        InvalidateUmaIntervalCacheSlot(cpuAddr);
        return false;
    }
    return true;
}

inline bool ComputeSubresourceDigestGuarded(
    UINT64 cpuAddr,
    UINT64 byteCount,
    uint64_t& outLo,
    uint64_t& outHi,
    bool& outHasNonZero) noexcept
{
    outLo = 0ull;
    outHi = 0ull;
    outHasNonZero = false;
    FullDigest128State st{};
    st.Init(byteCount);
    if (!UpdateFullDigestFromUmaGuarded(cpuAddr, byteCount, st)) {
        return false;
    }
    st.Finalize(outLo, outHi);
    outHasNonZero = st.HasNonZero();
    return true;
}

// Hash exactly the packed storage representation, without allocating a copy.
// A resolved base must describe every segment at its physical stride.
inline bool ComputeStorageDigestGuarded(const ScarlettSubresourceStorage& storage,
    uintptr_t base, uint64_t& lo, uint64_t& hi, bool& nonZero) noexcept
{
    lo = hi = 0ull;
    nonZero = false;
    FullDigest128State state{};
    state.Init(storage.PackedBytes());
    if (!VisitStorageSegments(storage, base,
            [&](uintptr_t va, size_t, size_t bytes) noexcept {
                return UpdateFullDigestFromUmaGuarded(va, bytes, state);
            })) return false;
    state.Finalize(lo, hi);
    nonZero = state.HasNonZero();
    return true;
}

} // namespace pc_compat::uma_upload_detail
