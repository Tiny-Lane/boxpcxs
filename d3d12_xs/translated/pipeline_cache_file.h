#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <string>

namespace pc_compat::translated_shader_cache {

// Single source of truth for the on-disk .psolib binary contract shared by the
// runtime and standalone precompiler. Version 5 replaces volatile per-boot
// DXGI adapter LUIDs with a deterministic 64-bit identity derived from stable
// PCI hardware IDs + UMD driver version so caches survive Windows reboots.
// Legacy v4 (and earlier) LUID-keyed blobs are rejected without fallback.
inline constexpr uint32_t kPipelineCacheMagic = 0x4c504350u; // PCPL
inline constexpr uint32_t kPipelineCacheVersion = 5u;
inline constexpr uint32_t kStablePipelineCacheVersion = kPipelineCacheVersion;

inline constexpr uint64_t kPipelineCacheFnvOffsetBasis = 14695981039346656037ull;
inline constexpr uint64_t kPipelineCacheFnvPrime = 1099511628211ull;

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

struct StablePipelineAdapterIdentity {
    uint32_t vendorId = 0u;
    uint32_t deviceId = 0u;
    uint32_t subSysId = 0u;
    uint32_t revision = 0u;
    uint64_t driverVersion = 0u;
    bool hasHardwareIds = false;
};

[[nodiscard]] inline uint64_t PipelineCacheHashUpdate(
    uint64_t hash, const void* data, size_t size) noexcept
{
    if (!data || size == 0u) {
        return hash;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < size; ++i) {
        hash ^= static_cast<uint64_t>(bytes[i]);
        hash *= kPipelineCacheFnvPrime;
    }
    return hash;
}

inline uint64_t PipelineCacheChecksum(const std::byte* data, size_t size) noexcept
{
    return PipelineCacheHashUpdate(kPipelineCacheFnvOffsetBasis, data, size);
}

// Computes a deterministic 64-bit FNV-1a hash over stable PCI hardware IDs and
// the effective UMD driver version. Unlike volatile per-boot AdapterLuid, this
// stays identical across Windows reboots while still separating GPUs and driver
// updates into distinct cache files.
[[nodiscard]] inline uint64_t ComputeStablePipelineAdapterHash(
    const StablePipelineAdapterIdentity& identity,
    uint64_t effectiveDriverVersion) noexcept
{
    static constexpr char kDomain[] = "PCPL-ADAPTER-V5";
    uint64_t hash = kPipelineCacheFnvOffsetBasis;
    hash = PipelineCacheHashUpdate(hash, kDomain, sizeof(kDomain) - 1u);
    hash = PipelineCacheHashUpdate(hash, &identity.vendorId, sizeof(identity.vendorId));
    hash = PipelineCacheHashUpdate(hash, &identity.deviceId, sizeof(identity.deviceId));
    hash = PipelineCacheHashUpdate(hash, &identity.subSysId, sizeof(identity.subSysId));
    hash = PipelineCacheHashUpdate(hash, &identity.revision, sizeof(identity.revision));
    hash = PipelineCacheHashUpdate(hash, &effectiveDriverVersion, sizeof(effectiveDriverVersion));
    return hash;
}

// Populates the 64-byte on-disk PCPL v5 header with the stable adapter hash
// (stored in adapterLow/adapterHigh) and exact PCI hardware IDs (reserved[0..3])
// instead of the volatile DXGI LUID.
[[nodiscard]] inline PipelineCacheHeader MakeStablePipelineCacheHeader(
    const StablePipelineAdapterIdentity& identity,
    uint64_t effectiveDriverVersion,
    uint32_t flags = 0u) noexcept
{
    const uint64_t stableHash = ComputeStablePipelineAdapterHash(identity, effectiveDriverVersion);
    PipelineCacheHeader header{};
    header.magic = kPipelineCacheMagic;
    header.version = kPipelineCacheVersion;
    header.adapterLow = static_cast<uint32_t>(stableHash & 0xFFFFFFFFull);
    header.adapterHigh = static_cast<int32_t>(static_cast<uint32_t>(stableHash >> 32u));
    header.driverVersion = effectiveDriverVersion;
    header.flags = flags;
    header.reserved[0] = identity.vendorId;
    header.reserved[1] = identity.deviceId;
    header.reserved[2] = identity.subSysId;
    header.reserved[3] = identity.revision;
    header.reserved[4] = 0u;
    return header;
}

[[nodiscard]] inline uint64_t ExtractStableAdapterHash(const PipelineCacheHeader& header) noexcept
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(header.adapterHigh)) << 32u) |
           static_cast<uint64_t>(header.adapterLow);
}

// Validates a v5 stable-identity .psolib header and payload checksum.
// Rejects legacy v4 LUID-keyed headers without fallback.
[[nodiscard]] inline bool ValidateStablePipelineCache(
    const PipelineCacheHeader& saved,
    const PipelineCacheHeader& expected,
    const std::byte* payload,
    size_t bytes) noexcept
{
    return bytes != 0u &&
           saved.magic == kPipelineCacheMagic &&
           saved.version == kPipelineCacheVersion &&
           expected.version == kPipelineCacheVersion &&
           saved.adapterLow == expected.adapterLow &&
           saved.adapterHigh == expected.adapterHigh &&
           saved.driverVersion == expected.driverVersion &&
           saved.flags == expected.flags &&
           saved.reserved == expected.reserved &&
           saved.payloadBytes == bytes &&
           saved.checksum == PipelineCacheChecksum(payload, bytes);
}

// Keeps the "pipeline_library_*.psolib" wildcard contract expected by tooling
// while keying the 16-hex identifier on the reboot-stable adapter hash.
[[nodiscard]] inline std::wstring FormatStablePipelineLibraryFileName(
    uint64_t stableAdapterHash)
{
    wchar_t name[64]{};
    swprintf_s(name, L"pipeline_library_%016llx.psolib",
               static_cast<unsigned long long>(stableAdapterHash));
    return std::wstring(name);
}

} // namespace pc_compat::translated_shader_cache
