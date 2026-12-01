#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d12.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pc_compat::translated_gfx {

// ---------------------------------------------------------------------------
// Xbox Series (GDKX gen9) primitive topology & PSO topology-type constants.
// Note that IA runtime topology (D3D_PRIMITIVE_TOPOLOGY) and PSO topology type
// (D3D12_PRIMITIVE_TOPOLOGY_TYPE) use distinct numeric encodings:
//   - IA D3D_PRIMITIVE_TOPOLOGY_RECTLIST             = 17 (0x11)
//   - IA D3D_PRIMITIVE_TOPOLOGY_LINELOOP             = 18 (0x12)
//   - IA D3D_PRIMITIVE_TOPOLOGY_QUADLIST             = 19 (0x13)
//   - IA D3D_PRIMITIVE_TOPOLOGY_QUADSTRIP            = 20 (0x14)
//   - PSO D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT     = 19 (0x13)
//   - PSO D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_QUAD     = 32 (0x20)
// ---------------------------------------------------------------------------
inline constexpr UINT kXboxPrimitiveTopologyRectList  = 17u;
inline constexpr UINT kXboxPrimitiveTopologyLineLoop  = 18u;
inline constexpr UINT kXboxPrimitiveTopologyQuadList  = 19u;
inline constexpr UINT kXboxPrimitiveTopologyQuadStrip = 20u;

inline constexpr UINT kXboxPrimitiveTopologyTypeRect  = 19u;
inline constexpr UINT kXboxPrimitiveTopologyTypeQuad  = 32u;

[[nodiscard]] inline constexpr bool IsXboxRectListTopology(D3D_PRIMITIVE_TOPOLOGY topology) noexcept
{
    return static_cast<UINT>(topology) == kXboxPrimitiveTopologyRectList;
}

[[nodiscard]] inline constexpr bool IsXboxRectListTopologyType(
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType) noexcept
{
    return static_cast<UINT>(topologyType) == kXboxPrimitiveTopologyTypeRect;
}

// Translates an Xbox IA runtime topology to Desktop D3D12 when a RECTLIST
// Geometry Shader is attached to the active graphics PSO. Because RECTLIST
// consumes 3 vertices per rectangle and Desktop TRIANGLELIST consumes 3
// vertices per input triangle, Direct, Indexed, and ExecuteIndirect draw counts
// pass through unchanged with exact SV_VertexID and SV_PrimitiveID preservation.
[[nodiscard]] inline constexpr D3D_PRIMITIVE_TOPOLOGY ResolveDesktopTopologyForRectList(
    D3D_PRIMITIVE_TOPOLOGY titleTopology, bool psoHasRectListGs) noexcept
{
    if (psoHasRectListGs && IsXboxRectListTopology(titleTopology)) {
        return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
    return titleTopology;
}

// ---------------------------------------------------------------------------
// Parsed VS output signature description used to synthesize a matching gs_6_0
// DXIL geometry shader with zero external compiler dependencies.
// ---------------------------------------------------------------------------
struct RectListSignatureElement {
    std::string semanticName;
    uint32_t semanticIndex = 0u;
    uint32_t systemValueType = 0u; // D3D_NAME (0=NONE, 1=SV_Position, 2=ClipDist, 3=CullDist, 4=RTArrayIdx, 5=VPArrayIdx)
    uint32_t componentType = 3u;   // D3D_REGISTER_COMPONENT_TYPE (1=UINT32, 2=SINT32, 3=FLOAT32)
    uint32_t registerIndex = 0u;
    uint8_t mask = 0u;             // 4-bit component mask (x=1, y=2, z=4, w=8)
    uint8_t minPrecision = 0u;
    uint8_t stream = 0u;
    // True for UINT32/SINT32, RT/VP array index, or PS nointerpolation floats.
    bool flatProvoking = false;
};

struct RectListSignature {
    std::vector<RectListSignatureElement> elements;
    int positionElementIndex = -1; // Index into elements[] of SV_Position
    uint32_t vectorCount = 0u;     // Max(registerIndex + 1) across elements
    uint64_t canonicalHash = 0ull; // Deterministic FNV-1a 64-bit signature key

    [[nodiscard]] bool Valid() const noexcept
    {
        return !elements.empty() && positionElementIndex >= 0 &&
               static_cast<size_t>(positionElementIndex) < elements.size() &&
               vectorCount > 0u && vectorCount <= 32u;
    }
};

// Parses the OSG1 (or OSGN) chunk of a translated VS DXIL container.
[[nodiscard]] bool ParseVsOutputSignatureFromDxil(
    std::span<const uint8_t> vsDxil,
    RectListSignature& outSignature) noexcept;

// Optional refinement: inspects a paired PS DXIL container's PSV0 signature
// elements to mark any float attribute declared 'nointerpolation' (Constant)
// as flatProvoking so the synthesized GS broadcasts vertex 0 identically to
// both emitted triangles.
void AnnotateFlatElementsFromPsDxil(
    std::span<const uint8_t> psDxil,
    RectListSignature& inOutSignature) noexcept;

// Computes/recomputes canonicalHash for a RectListSignature.
[[nodiscard]] uint64_t ComputeRectListSignatureHash(const RectListSignature& signature) noexcept;

// Synthesizes a complete, signed (DXBC modified-MD5), DXIL 1.0 (gs_6_0)
// Geometry Shader container matching 'signature' with zero resource bindings
// and zero runtime compiler DLL dependencies.
[[nodiscard]] bool SynthesizeRectListGsDxil(
    const RectListSignature& signature,
    std::vector<uint8_t>& outDxil) noexcept;

// ---------------------------------------------------------------------------
// Thread-safe signature-keyed cache of synthesized gs_6_0 DXIL containers.
// Typical titles have ~200 distinct VS output signatures shared across
// thousands of graphics PSOs; caching keeps synthesis amortized near zero.
// ---------------------------------------------------------------------------
struct RectListGsBlob {
    uint64_t signatureHash = 0ull;
    std::vector<uint8_t> dxil;

    [[nodiscard]] D3D12_SHADER_BYTECODE Bytecode() const noexcept
    {
        return {dxil.data(), dxil.size()};
    }

    [[nodiscard]] bool Valid() const noexcept { return !dxil.empty(); }
};

class RectListGsCache {
public:
    RectListGsCache();
    ~RectListGsCache();
    RectListGsCache(const RectListGsCache&) = delete;
    RectListGsCache& operator=(const RectListGsCache&) = delete;

    // Returns a cached or freshly synthesized gs_6_0 DXIL blob for the VS/PS pair.
    // Returns nullptr if vsDxil lacks a valid OSG1/SV_Position signature.
    [[nodiscard]] std::shared_ptr<const RectListGsBlob> GetOrSynthesize(
        std::span<const uint8_t> vsDxil,
        std::span<const uint8_t> psDxil = {}) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Process-wide default RECTLIST GS cache shared by LazyGraphicsPsoMaterializer
// and device PSO creation paths.
[[nodiscard]] RectListGsCache& AcquireGlobalRectListGsCache() noexcept;

// ---------------------------------------------------------------------------
// PSO fixed-state & PipelineLibrary cache-key integration helpers.
// ---------------------------------------------------------------------------

// Applies Desktop D3D12 fixed-state adjustments for a RECTLIST PSO:
//   - attaches gsBytecode to desc.GS
//   - sets desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
//   - sets desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE
inline void ApplyRectListPsoFixedState(
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    D3D12_SHADER_BYTECODE gsBytecode) noexcept
{
    desc.GS = gsBytecode;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
}

// Appends a deterministic suffix to a TranslatedPipelineLibrary cache key so
// RECTLIST GS-augmented PSOs never collide with non-GS TRIANGLELIST PSOs in
// in-memory dedup or on-disk .psolib caches.
inline void AppendRectListPsoKeySuffix(std::wstring& cacheKey, uint64_t gsSignatureHash)
{
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    wchar_t tag[22]{L'_', L'r', L'l', L'g', L's', L'_'};
    for (int i = 0; i < 16; ++i) {
        tag[6 + i] = kHex[(gsSignatureHash >> ((15 - i) * 4)) & 0xFu];
    }
    cacheKey.append(tag, 22u);
}

struct StencilFaceMasks {
    UINT8 read;
    UINT8 write;
};

// The base descriptor owns the common state and front masks. Keep only the
// state that requires a newer stream subobject alongside it.
struct GraphicsDepthStencilState {
    bool depthBounds = false;
    std::optional<StencilFaceMasks> backFaceMasks;

    [[nodiscard]] bool RequiresStream() const noexcept {
        return depthBounds || backFaceMasks.has_value();
    }

    [[nodiscard]] D3D12_DEPTH_STENCIL_DESC1 ToDesc1(
        const D3D12_DEPTH_STENCIL_DESC& desc) const noexcept
    {
        return {desc.DepthEnable, desc.DepthWriteMask, desc.DepthFunc, desc.StencilEnable,
                desc.StencilReadMask, desc.StencilWriteMask, desc.FrontFace, desc.BackFace,
                depthBounds ? TRUE : FALSE};
    }

    template<class Append>
    auto AppendSubobject(const D3D12_DEPTH_STENCIL_DESC& desc, Append&& append) const
    {
        if (backFaceMasks) {
            const auto face = [](const D3D12_DEPTH_STENCILOP_DESC& op, UINT8 read, UINT8 write)
                -> D3D12_DEPTH_STENCILOP_DESC1 {
                return {op.StencilFailOp, op.StencilDepthFailOp, op.StencilPassOp, op.StencilFunc,
                        read, write};
            };
            const D3D12_DEPTH_STENCIL_DESC2 state{
                desc.DepthEnable, desc.DepthWriteMask, desc.DepthFunc, desc.StencilEnable,
                face(desc.FrontFace, desc.StencilReadMask, desc.StencilWriteMask),
                face(desc.BackFace, backFaceMasks->read, backFaceMasks->write),
                depthBounds ? TRUE : FALSE};
            return append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, state);
        }
        if (depthBounds) {
            return append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, ToDesc1(desc));
        }
        return append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, desc);
    }
};

// Includes the RECTLIST geometry shader and the selected depth-stencil subobject.
[[nodiscard]] bool BuildRectListGraphicsPipelineStream(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    const GraphicsDepthStencilState& depthStencil,
    std::array<std::byte, 1024u>& outStorage,
    D3D12_PIPELINE_STATE_STREAM_DESC& outStream) noexcept;

} // namespace pc_compat::translated_gfx
