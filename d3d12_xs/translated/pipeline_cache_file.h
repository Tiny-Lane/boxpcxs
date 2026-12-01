#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace pc_compat::translated_shader_cache {

// Both the runtime and standalone precompiler must use the same on-disk
// contract. Version 4 replaces guest-derived keys with host-code identities.
// Old blobs are not loaded or migrated: they cannot prove the new identity.
inline constexpr uint32_t kPipelineCacheMagic = 0x4c504350u; // PCPL
inline constexpr uint32_t kPipelineCacheVersion = 4u;

struct PipelineCacheHeader {
    uint32_t magic = kPipelineCacheMagic;
    uint32_t version = kPipelineCacheVersion;
    uint32_t adapterLow = 0u;
    int32_t adapterHigh = 0;
    uint64_t driverVersion = 0u;
    uint64_t payloadBytes = 0u;
    uint64_t checksum = 0u;
    uint32_t flags = 0u;
    std::array<uint32_t, 5> reserved{};
};
static_assert(sizeof(PipelineCacheHeader) == 64);
static_assert(offsetof(PipelineCacheHeader, checksum) == 32);

inline uint64_t PipelineCacheChecksum(const std::byte* data, size_t size) noexcept
{
    uint64_t value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        value ^= std::to_integer<uint8_t>(data[i]);
        value *= 1099511628211ull;
    }
    return value;
}

} // namespace pc_compat::translated_shader_cache
