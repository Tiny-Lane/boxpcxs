#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pc_compat::translated_shader_cache {

class PackCache;
struct PackIndexEntry;
struct StaticSamplerSpec;
struct TranslatedComputePlan;

// Canonical 10-word representation of a normalized desktop static sampler
// state (filter, address U/V/W, MipLODBias bits, MaxAnisotropy, comparison,
// border color, MinLOD bits, MaxLOD bits). Negative zero floats are canonicalized
// to +0.0f so identical hardware samplers never split root signatures or tables.
using StaticSamplerWords = std::array<uint32_t, 10>;

[[nodiscard]] inline float NormalizeStaticSamplerFloat(float value) noexcept
{
    if (!(value == value)) {
        return 0.0f;
    }
    return (value == 0.0f) ? 0.0f : value;
}

// D3D12 rejects static sampler MipLODBias outside [-16.0f, 15.99f] (GFX10 encodes [-32, +31.996]).
[[nodiscard]] inline float NormalizeStaticSamplerMipLodBias(float value) noexcept
{
    if (!(value == value)) {
        return 0.0f;
    }
    if (value < -16.0f) {
        return -16.0f;
    }
    if (value > 15.99f) {
        return 15.99f;
    }
    return (value == 0.0f) ? 0.0f : value;
}

[[nodiscard]] inline StaticSamplerWords EncodeStaticSamplerWords(
    const D3D12_STATIC_SAMPLER_DESC& sd) noexcept
{
    return {
        static_cast<uint32_t>(sd.Filter),
        static_cast<uint32_t>(sd.AddressU),
        static_cast<uint32_t>(sd.AddressV),
        static_cast<uint32_t>(sd.AddressW),
        std::bit_cast<uint32_t>(NormalizeStaticSamplerMipLodBias(sd.MipLODBias)),
        sd.MaxAnisotropy,
        static_cast<uint32_t>(sd.ComparisonFunc),
        static_cast<uint32_t>(sd.BorderColor),
        std::bit_cast<uint32_t>(NormalizeStaticSamplerFloat(sd.MinLOD)),
        std::bit_cast<uint32_t>(NormalizeStaticSamplerFloat(sd.MaxLOD))
    };
}

struct TranslationCacheTelemetry {
    uint64_t rootSigInternHits = 0ull;
    uint64_t rootSigInternMisses = 0ull;
    uint64_t rootSigInternEntries = 0ull;
    uint64_t computePlanHits = 0ull;
    uint64_t computePlanMisses = 0ull;
    uint64_t computePlanEntries = 0ull;
};

[[nodiscard]] TranslationCacheTelemetry SnapshotTranslationCacheTelemetry() noexcept;

// Cached per-device capability queries (cleared on ReleaseDeviceTranslationCaches).
[[nodiscard]] bool DeviceSupportsSm66Cached(ID3D12Device* device) noexcept;
[[nodiscard]] bool DeviceSupportsAnisoPointMipCached(ID3D12Device* device) noexcept;
[[nodiscard]] bool DeviceSupportsRaytracingTier11Cached(ID3D12Device* device) noexcept;

// Deterministic per-device static sampler priming registry.
// A static-sampler PSO may only use a cross-process deterministic "_ss"
// PipelineLibrary key when every static sampler in its root signature was
// primed in canonical order on this device.
void RecordPrimedStaticSamplersForDevice(
    ID3D12Device* device,
    std::span<const StaticSamplerWords> orderedWords) noexcept;
[[nodiscard]] bool QueryPrimedStaticSamplerPlaces(
    ID3D12Device* device,
    std::span<const D3D12_STATIC_SAMPLER_DESC> samplers,
    std::vector<uint32_t>* outPlaces = nullptr) noexcept;
[[nodiscard]] bool AreDeviceStaticSamplersPrimed(ID3D12Device* device) noexcept;
[[nodiscard]] uint64_t QueryPrimedStaticSamplerOrderDigest(ID3D12Device* device) noexcept;

// Content-addressed Root Signature intern cache per ID3D12Device.
// Deduplicates identical translated root layouts across thousands of shaders,
// sharing both the live ID3D12RootSignature and its serialized byte blob.
HRESULT InternTranslatedRootSignature(
    ID3D12Device* device,
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot,
    std::shared_ptr<const std::vector<uint8_t>>& outSerializedBlob,
    bool* outCacheHit = nullptr) noexcept;

// Immutable compute binding plan + root signature reuse cache keyed by
// (device, pack, pack-entry).
[[nodiscard]] bool LookupCachedComputePlan(
    ID3D12Device* device,
    const PackCache* pack,
    const PackIndexEntry* entry,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& outRoot,
    std::shared_ptr<const TranslatedComputePlan>& outPlan) noexcept;
void StoreCachedComputePlan(
    ID3D12Device* device,
    const PackCache* pack,
    const PackIndexEntry* entry,
    const Microsoft::WRL::ComPtr<ID3D12RootSignature>& root,
    const std::shared_ptr<const TranslatedComputePlan>& plan) noexcept;

// Releases all cached COM root signatures, compute plans, feature flags, and
// primed sampler metadata associated with a device before device teardown.
void ReleaseDeviceTranslationCaches(ID3D12Device* device) noexcept;

class ScopedDeviceTranslationCacheCleanup {
public:
    explicit ScopedDeviceTranslationCacheCleanup(ID3D12Device* device) noexcept
        : device_(device)
    {
    }
    ~ScopedDeviceTranslationCacheCleanup()
    {
        if (device_) {
            ReleaseDeviceTranslationCaches(device_);
        }
    }
    ScopedDeviceTranslationCacheCleanup(const ScopedDeviceTranslationCacheCleanup&) = delete;
    ScopedDeviceTranslationCacheCleanup& operator=(const ScopedDeviceTranslationCacheCleanup&) = delete;

private:
    ID3D12Device* device_ = nullptr;
};

// Single source of truth for PipelineLibrary key construction and validation
// shared by runtime compute/graphics, host prewarm, and offline precompile_shaders.
inline constexpr std::wstring_view kStaticSamplerPsoKeySuffix = L"_ss";
inline constexpr std::wstring_view kLazyComputeJobKeyPrefix = L"lazy_compute_job_";
inline constexpr std::wstring_view kGraphicsPrewarmJobKeyPrefix = L"gfx_prewarm_";
inline constexpr std::wstring_view kHostGraphicsPrewarmJobKeyPrefix = L"host_gfx_prewarm_";

[[nodiscard]] bool IsStaticSamplerPsoCacheKey(std::wstring_view key) noexcept;
[[nodiscard]] bool HasProcessScopedRootPsoCacheTag(std::wstring_view key) noexcept;
[[nodiscard]] bool CanUseDiskLibraryForPsoCacheKey(
    std::wstring_view key, bool allowStaticSamplerDiskCache) noexcept;
void AppendStaticSamplerPsoCacheSuffix(
    std::wstring& key,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest = 0ull);
[[nodiscard]] std::wstring BuildUnifiedComputePsoCacheKey(
    const std::array<uint8_t, 32>& hostPipelineIdentity,
    bool hasStaticSamplers,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest = 0ull);
[[nodiscard]] std::wstring BuildUnifiedGraphicsPsoCacheKey(
    wchar_t tag,
    const std::array<uint8_t, 32>& hostPipelineIdentity,
    uint64_t stateHash,
    bool isRectListVariant,
    uint64_t rectListGsSignatureHash,
    bool hasStaticSamplers,
    const ID3D12RootSignature* root,
    bool allowDeterministicStaticSamplerKey,
    uint64_t staticSamplerOrderDigest = 0ull);

} // namespace pc_compat::translated_shader_cache
