#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace pc_compat::hash {

inline constexpr uint64_t kFnv1a64OffsetBasis = 14695981039346656037ull;
inline constexpr uint64_t kFnv1a64Prime = 1099511628211ull;
inline constexpr uint64_t kAltFnv1a64OffsetBasis = 0x9E3779B97F4A7C15ull;
inline constexpr uint64_t kAltFnv1a64Prime = 0x100000001B3ull ^ 0xBF58476D1CE4E5B9ull;
inline constexpr uint64_t kFibHash64Multiplier = 0x9E3779B97F4A7C15ull;

[[nodiscard]] inline uint64_t Fnv1a64Update(
    uint64_t h,
    const void* data,
    size_t bytes,
    uint64_t prime = kFnv1a64Prime) noexcept
{
    if (!data || bytes == 0u) {
        return h;
    }
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < bytes; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= prime;
    }
    return h;
}

[[nodiscard]] inline uint64_t Fnv1a64Bytes(
    const void* data,
    size_t bytes,
    uint64_t seed = kFnv1a64OffsetBasis) noexcept
{
    return Fnv1a64Update(seed, data, bytes, kFnv1a64Prime);
}

template <typename T>
[[nodiscard]] inline uint64_t Fnv1a64Value(uint64_t h, const T& value) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    return Fnv1a64Update(h, &value, sizeof(T), kFnv1a64Prime);
}

struct StreamFnv1a64 {
    uint64_t state = kFnv1a64OffsetBasis;

    void Update(const void* data, size_t bytes) noexcept
    {
        state = Fnv1a64Update(state, data, bytes, kFnv1a64Prime);
    }

    template <typename T>
    void UpdateValue(const T& value) noexcept
    {
        state = Fnv1a64Value(state, value);
    }

    [[nodiscard]] uint64_t Digest() const noexcept { return state; }
};

[[nodiscard]] inline constexpr uint64_t SplitMix64(uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31u);
}

[[nodiscard]] inline constexpr uint64_t FibHash64(uint64_t x) noexcept
{
    x ^= x >> 16u;
    return x * kFibHash64Multiplier;
}

} // namespace pc_compat::hash
