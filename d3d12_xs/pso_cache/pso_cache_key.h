#pragma once

#include "pso_cache_formats.h"

#include <d3d12.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

namespace pc_compat {
namespace diagnostic_pso_detail {

// {D8E62D4A-4B53-42E9-8D4B-41E72B47A910}
inline constexpr GUID kRootSignatureSentinelIid = {
    0xd8e62d4a, 0x4b53, 0x42e9, {0x8d, 0x4b, 0x41, 0xe7, 0x2b, 0x47, 0xa9, 0x10}
};

// Base GUID whose Data4 is XORed with each cache instance's monotonic 64-bit ID,
// so even multiple caches on the same ID3D12Device never collide on private data.
// {92A4C1F0-8F24-4B76-A31B-6C2150D38841}
inline constexpr GUID kRootSignatureSentinelPrivateDataBaseGuid = {
    0x92a4c1f0, 0x8f24, 0x4b76, {0xa3, 0x1b, 0x6c, 0x21, 0x50, 0xd3, 0x88, 0x41}
};

inline GUID MakeCacheScopedGuid(uint64_t cacheInstanceId) noexcept
{
    GUID guid = kRootSignatureSentinelPrivateDataBaseGuid;
    uint64_t tail = 0;
    std::memcpy(&tail, guid.Data4, sizeof(tail));
    tail ^= (cacheInstanceId * 0x9E3779B97F4A7C15ULL);
    std::memcpy(guid.Data4, &tail, sizeof(tail));
    return guid;
}

inline uint32_t CanonicalFloatBits(float value) noexcept
{
    if (value == 0.0f) {
        return 0u; // Collapse -0.0f and +0.0f.
    }
    return std::bit_cast<uint32_t>(value);
}

inline uint8_t CanonicalBool(BOOL value) noexcept
{
    return value != FALSE ? 1u : 0u;
}

struct CanonicalRenderTargetBlendKey {
    uint8_t blendEnable = 0;
    uint8_t logicOpEnable = 0;
    uint8_t renderTargetWriteMask = 0;
    uint8_t reserved = 0;
    uint32_t srcBlend = 0;
    uint32_t destBlend = 0;
    uint32_t blendOp = 0;
    uint32_t srcBlendAlpha = 0;
    uint32_t destBlendAlpha = 0;
    uint32_t blendOpAlpha = 0;
    uint32_t logicOp = 0;

    bool operator==(const CanonicalRenderTargetBlendKey&) const noexcept = default;
};

struct CanonicalDepthStencilOpKey {
    uint32_t stencilFailOp = 0;
    uint32_t stencilDepthFailOp = 0;
    uint32_t stencilPassOp = 0;
    uint32_t stencilFunc = 0;

    bool operator==(const CanonicalDepthStencilOpKey&) const noexcept = default;
};

// Contains EVERY field that influences pc_compat::CreateDiagnosticGraphicsReplacement:
//   - Canonical COM IUnknown* + monotonic COM-lifetime generation of pRootSignature
//   - Effective hasPixelShader + 16-bit psOutputSignatureMask (distinguishes
//     depth-only / null-PS vs float-RT vs uint-RT vs sint-RT and active RTV slots)
//   - Full BlendState, SampleMask, RasterizerState, DepthStencilState
//   - IBStripCutValue, PrimitiveTopologyType
//   - NumRenderTargets, all 8 RTVFormats, normalized DSVFormat
//   - SampleDesc (Count, Quality), NodeMask, Flags
struct CanonicalGenericGraphicsKey {
    std::uintptr_t rootUnknown = 0;
    uint64_t rootGeneration = 0;

    uint8_t hasPixelShader = 0;
    uint8_t alphaToCoverageEnable = 0;
    uint8_t independentBlendEnable = 0;
    uint8_t frontCounterClockwise = 0;

    uint8_t depthClipEnable = 0;
    uint8_t multisampleEnable = 0;
    uint8_t antialiasedLineEnable = 0;
    uint8_t depthEnable = 0;

    uint8_t stencilEnable = 0;
    uint8_t stencilReadMask = 0;
    uint8_t stencilWriteMask = 0;
    uint8_t reserved = 0;
    uint16_t psOutputSignatureMask = 0;
    uint16_t reserved16 = 0;

    std::array<CanonicalRenderTargetBlendKey, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> renderTargetBlend{};

    uint32_t sampleMask = 0;
    uint32_t fillMode = 0;
    uint32_t cullMode = 0;
    int32_t depthBias = 0;
    uint32_t depthBiasClampBits = 0;
    uint32_t slopeScaledDepthBiasBits = 0;
    uint32_t forcedSampleCount = 0;
    uint32_t conservativeRaster = 0;

    uint32_t depthWriteMask = 0;
    uint32_t depthFunc = 0;
    CanonicalDepthStencilOpKey frontFace{};
    CanonicalDepthStencilOpKey backFace{};

    uint32_t ibStripCutValue = 0;
    uint32_t primitiveTopologyType = 0;
    uint32_t numRenderTargets = 0;
    std::array<uint32_t, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvFormats{};
    uint32_t dsvFormat = 0;
    uint32_t sampleCount = 0;
    uint32_t sampleQuality = 0;
    uint32_t nodeMask = 0;
    uint32_t flags = 0;

    bool operator==(const CanonicalGenericGraphicsKey&) const noexcept = default;
};

inline CanonicalGenericGraphicsKey BuildCanonicalKey(
    const void* rootUnknown,
    uint64_t rootGeneration,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    CanonicalGenericGraphicsKey key{};
    key.rootUnknown = reinterpret_cast<std::uintptr_t>(rootUnknown);
    key.rootGeneration = rootGeneration;

    const uint16_t psOutputMask = ComputeDiagnosticPsOutputSignatureMask(desc);
    key.psOutputSignatureMask = psOutputMask;
    key.hasPixelShader = psOutputMask != 0u ? 1u : 0u;
    key.alphaToCoverageEnable = CanonicalBool(desc.BlendState.AlphaToCoverageEnable);
    key.independentBlendEnable = CanonicalBool(desc.BlendState.IndependentBlendEnable);
    key.frontCounterClockwise = CanonicalBool(desc.RasterizerState.FrontCounterClockwise);

    key.depthClipEnable = CanonicalBool(desc.RasterizerState.DepthClipEnable);
    key.multisampleEnable = CanonicalBool(desc.RasterizerState.MultisampleEnable);
    key.antialiasedLineEnable = CanonicalBool(desc.RasterizerState.AntialiasedLineEnable);
    key.depthEnable = CanonicalBool(desc.DepthStencilState.DepthEnable);

    key.stencilEnable = CanonicalBool(desc.DepthStencilState.StencilEnable);
    key.stencilReadMask = desc.DepthStencilState.StencilReadMask;
    key.stencilWriteMask = desc.DepthStencilState.StencilWriteMask;

    for (size_t i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const auto& src = desc.BlendState.RenderTarget[i];
        auto& dst = key.renderTargetBlend[i];
        dst.blendEnable = CanonicalBool(src.BlendEnable);
        dst.logicOpEnable = CanonicalBool(src.LogicOpEnable);
        dst.renderTargetWriteMask = src.RenderTargetWriteMask;
        dst.srcBlend = static_cast<uint32_t>(src.SrcBlend);
        dst.destBlend = static_cast<uint32_t>(src.DestBlend);
        dst.blendOp = static_cast<uint32_t>(src.BlendOp);
        dst.srcBlendAlpha = static_cast<uint32_t>(src.SrcBlendAlpha);
        dst.destBlendAlpha = static_cast<uint32_t>(src.DestBlendAlpha);
        dst.blendOpAlpha = static_cast<uint32_t>(src.BlendOpAlpha);
        dst.logicOp = static_cast<uint32_t>(src.LogicOp);
    }

    key.sampleMask = desc.SampleMask;
    key.fillMode = static_cast<uint32_t>(desc.RasterizerState.FillMode);
    key.cullMode = static_cast<uint32_t>(desc.RasterizerState.CullMode);
    key.depthBias = desc.RasterizerState.DepthBias;
    key.depthBiasClampBits = CanonicalFloatBits(desc.RasterizerState.DepthBiasClamp);
    key.slopeScaledDepthBiasBits = CanonicalFloatBits(desc.RasterizerState.SlopeScaledDepthBias);
    key.forcedSampleCount = desc.RasterizerState.ForcedSampleCount;
    key.conservativeRaster = static_cast<uint32_t>(desc.RasterizerState.ConservativeRaster);

    key.depthWriteMask = static_cast<uint32_t>(desc.DepthStencilState.DepthWriteMask);
    key.depthFunc = static_cast<uint32_t>(desc.DepthStencilState.DepthFunc);
    key.frontFace = {
        static_cast<uint32_t>(desc.DepthStencilState.FrontFace.StencilFailOp),
        static_cast<uint32_t>(desc.DepthStencilState.FrontFace.StencilDepthFailOp),
        static_cast<uint32_t>(desc.DepthStencilState.FrontFace.StencilPassOp),
        static_cast<uint32_t>(desc.DepthStencilState.FrontFace.StencilFunc),
    };
    key.backFace = {
        static_cast<uint32_t>(desc.DepthStencilState.BackFace.StencilFailOp),
        static_cast<uint32_t>(desc.DepthStencilState.BackFace.StencilDepthFailOp),
        static_cast<uint32_t>(desc.DepthStencilState.BackFace.StencilPassOp),
        static_cast<uint32_t>(desc.DepthStencilState.BackFace.StencilFunc),
    };

    key.ibStripCutValue = static_cast<uint32_t>(desc.IBStripCutValue);
    key.primitiveTopologyType = static_cast<uint32_t>(desc.PrimitiveTopologyType);
    key.numRenderTargets = desc.NumRenderTargets;
    for (size_t i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        key.rtvFormats[i] = static_cast<uint32_t>(desc.RTVFormats[i]);
    }
    key.dsvFormat = static_cast<uint32_t>(desc.DSVFormat);
    key.sampleCount = desc.SampleDesc.Count;
    key.sampleQuality = desc.SampleDesc.Quality;
    key.nodeMask = desc.NodeMask;
    key.flags = static_cast<uint32_t>(desc.Flags);
    return key;
}

struct CanonicalGenericGraphicsKeyHash {
    static void Mix(uint64_t& h, uint64_t v) noexcept
    {
        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6u) + (h >> 2u);
    }

    size_t operator()(const CanonicalGenericGraphicsKey& k) const noexcept
    {
        uint64_t h = 0xCBF29CE484222325ULL;
        Mix(h, static_cast<uint64_t>(k.rootUnknown));
        Mix(h, k.rootGeneration);

        const uint64_t packedFlags =
            (static_cast<uint64_t>(k.hasPixelShader) << 0u) |
            (static_cast<uint64_t>(k.alphaToCoverageEnable) << 1u) |
            (static_cast<uint64_t>(k.independentBlendEnable) << 2u) |
            (static_cast<uint64_t>(k.frontCounterClockwise) << 3u) |
            (static_cast<uint64_t>(k.depthClipEnable) << 4u) |
            (static_cast<uint64_t>(k.multisampleEnable) << 5u) |
            (static_cast<uint64_t>(k.antialiasedLineEnable) << 6u) |
            (static_cast<uint64_t>(k.depthEnable) << 7u) |
            (static_cast<uint64_t>(k.stencilEnable) << 8u) |
            (static_cast<uint64_t>(k.stencilReadMask) << 16u) |
            (static_cast<uint64_t>(k.stencilWriteMask) << 24u) |
            (static_cast<uint64_t>(k.psOutputSignatureMask) << 32u);
        Mix(h, packedFlags);

        for (const auto& rt : k.renderTargetBlend) {
            Mix(h, (static_cast<uint64_t>(rt.blendEnable) << 0u) |
                   (static_cast<uint64_t>(rt.logicOpEnable) << 8u) |
                   (static_cast<uint64_t>(rt.renderTargetWriteMask) << 16u) |
                   (static_cast<uint64_t>(rt.srcBlend) << 32u));
            Mix(h, static_cast<uint64_t>(rt.destBlend) | (static_cast<uint64_t>(rt.blendOp) << 32u));
            Mix(h, static_cast<uint64_t>(rt.srcBlendAlpha) | (static_cast<uint64_t>(rt.destBlendAlpha) << 32u));
            Mix(h, static_cast<uint64_t>(rt.blendOpAlpha) | (static_cast<uint64_t>(rt.logicOp) << 32u));
        }

        Mix(h, static_cast<uint64_t>(k.sampleMask) | (static_cast<uint64_t>(k.fillMode) << 32u));
        Mix(h, static_cast<uint64_t>(k.cullMode) | (static_cast<uint64_t>(static_cast<uint32_t>(k.depthBias)) << 32u));
        Mix(h, static_cast<uint64_t>(k.depthBiasClampBits) | (static_cast<uint64_t>(k.slopeScaledDepthBiasBits) << 32u));
        Mix(h, static_cast<uint64_t>(k.forcedSampleCount) | (static_cast<uint64_t>(k.conservativeRaster) << 32u));
        Mix(h, static_cast<uint64_t>(k.depthWriteMask) | (static_cast<uint64_t>(k.depthFunc) << 32u));
        Mix(h, static_cast<uint64_t>(k.frontFace.stencilFailOp) | (static_cast<uint64_t>(k.frontFace.stencilDepthFailOp) << 32u));
        Mix(h, static_cast<uint64_t>(k.frontFace.stencilPassOp) | (static_cast<uint64_t>(k.frontFace.stencilFunc) << 32u));
        Mix(h, static_cast<uint64_t>(k.backFace.stencilFailOp) | (static_cast<uint64_t>(k.backFace.stencilDepthFailOp) << 32u));
        Mix(h, static_cast<uint64_t>(k.backFace.stencilPassOp) | (static_cast<uint64_t>(k.backFace.stencilFunc) << 32u));
        Mix(h, static_cast<uint64_t>(k.ibStripCutValue) | (static_cast<uint64_t>(k.primitiveTopologyType) << 32u));
        Mix(h, static_cast<uint64_t>(k.numRenderTargets) | (static_cast<uint64_t>(k.dsvFormat) << 32u));
        for (size_t i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; i += 2) {
            Mix(h, static_cast<uint64_t>(k.rtvFormats[i]) | (static_cast<uint64_t>(k.rtvFormats[i + 1]) << 32u));
        }
        Mix(h, static_cast<uint64_t>(k.sampleCount) | (static_cast<uint64_t>(k.sampleQuality) << 32u));
        Mix(h, static_cast<uint64_t>(k.nodeMask) | (static_cast<uint64_t>(k.flags) << 32u));
        return static_cast<size_t>(h);
    }
};

} // namespace diagnostic_pso_detail
} // namespace pc_compat
