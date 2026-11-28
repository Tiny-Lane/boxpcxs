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

[[nodiscard]] inline constexpr bool IsXboxQuadListTopology(D3D_PRIMITIVE_TOPOLOGY topology) noexcept
{
    return static_cast<UINT>(topology) == kXboxPrimitiveTopologyQuadList;
}

[[nodiscard]] inline constexpr bool IsXboxRectListTopologyType(
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType) noexcept
{
    return static_cast<UINT>(topologyType) == kXboxPrimitiveTopologyTypeRect;
}

[[nodiscard]] inline constexpr bool IsXboxQuadListTopologyType(
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType) noexcept
{
    return static_cast<UINT>(topologyType) == kXboxPrimitiveTopologyTypeQuad;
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
// Provable RECTLIST geometry & coordinate semantics (CPU reference oracle).
//
// Given 3 clip-space vertices v[0], v[1], v[2] emitted by the vertex shader:
//   1. Project to 2D NDC q[i] = v[i].xy / safeW(v[i].w), where safeW(0) = 1.
//   2. Evaluate corner dot products:
//        d0 = dot(q1 - q0, q2 - q0)
//        d1 = dot(q2 - q1, q0 - q1)
//        d2 = dot(q0 - q2, q1 - q2)
//      For any axis-aligned or rotated rectangle in NDC (all 24 vertex
//      orderings and corner omissions, at any aspect ratio), the unique
//      right-angle corner c satisfies d_c == 0 < min(d_a, d_b).
//      Deterministic tie-break prefers c = 0, then 1, then 2:
//        c1 = (d1 < d0) && (d1 <= d2)
//        c2 = (d2 < d0) && (d2 < d1)
//   3. Choose cyclic (even) permutation (c, a, b) = (c, (c+1)%3, (c+2)%3).
//      Because (c, a, b) is an even permutation of (0, 1, 2), triangle
//      (v[c], v[a], v[b]) has the exact same winding as (v[0], v[1], v[2]).
//   4. Synthesize the 4th corner in homogeneous clip space:
//        v3 = v[a] + v[b] - v[c]
//      For both constant-w 2D rects and perspective-projected 3D parallelograms
//      (where M*(Pa + Pb - Pc) == M*Pa + M*Pb - M*Pc), linear clip-space
//      combination is exact.
//   5. Emit 4-vertex TriangleStrip [v[c], v[a], v[b], v3]:
//        Tri 0 = (v[c], v[a], v[b])
//        Tri 1 = (v[a], v3,   v[b])
//      SignedArea(Tri 1) == SignedArea(Tri 0) == SignedArea(v0, v1, v2), and
//      every interpolated float attribute A3 = Aa + Ab - Ac produces the exact
//      same affine/perspective-correct plane across both triangles with zero
//      diagonal seam.
//   6. Flat / integer attributes (UINT32, SINT32, SV_RenderTargetArrayIndex,
//      SV_ViewportArrayIndex, and PS nointerpolation floats) broadcast the
//      provoking vertex v[0] to all 4 strip vertices so both triangles observe
//      the identical flat value.
//   7. Per Xbox D3D12.XS RECTLIST rasterization rules, backface culling is
//      disabled (D3D12_CULL_MODE_NONE) on the RECTLIST PSO variant.
// ---------------------------------------------------------------------------
struct RectListCornerSelection {
    uint8_t corner = 0u; // c in {0, 1, 2}: right-angle corner
    uint8_t diagA  = 1u; // (c + 1) % 3
    uint8_t diagB  = 2u; // (c + 2) % 3
};

struct RectListFloat4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;
};

[[nodiscard]] inline RectListCornerSelection SelectRectListCornerClipSpace(
    const RectListFloat4& v0,
    const RectListFloat4& v1,
    const RectListFloat4& v2) noexcept
{
    const auto safeW = [](float w) noexcept { return (w == 0.0f) ? 1.0f : w; };
    const float w0 = safeW(v0.w);
    const float w1 = safeW(v1.w);
    const float w2 = safeW(v2.w);
    const float q0x = v0.x / w0;
    const float q0y = v0.y / w0;
    const float q1x = v1.x / w1;
    const float q1y = v1.y / w1;
    const float q2x = v2.x / w2;
    const float q2y = v2.y / w2;

    const float d0 = (q1x - q0x) * (q2x - q0x) + (q1y - q0y) * (q2y - q0y);
    const float d1 = (q2x - q1x) * (q0x - q1x) + (q2y - q1y) * (q0y - q1y);
    const float d2 = (q0x - q2x) * (q1x - q2x) + (q0y - q2y) * (q1y - q2y);

    const bool c1 = (d1 < d0) && (d1 <= d2);
    const bool c2 = (d2 < d0) && (d2 < d1);
    if (c1) {
        return {1u, 2u, 0u};
    }
    if (c2) {
        return {2u, 0u, 1u};
    }
    return {0u, 1u, 2u};
}

[[nodiscard]] inline RectListFloat4 SynthesizeRectListFourthVertexFloat4(
    const RectListFloat4& vc,
    const RectListFloat4& va,
    const RectListFloat4& vb) noexcept
{
    return {
        (va.x + vb.x) - vc.x,
        (va.y + vb.y) - vc.y,
        (va.z + vb.z) - vc.z,
        (va.w + vb.w) - vc.w,
    };
}

inline void ExpandRectListTriangleStripCpu(
    const RectListFloat4 (&inPos)[3],
    RectListFloat4 (&outStripPos)[4],
    RectListCornerSelection* outSelection = nullptr) noexcept
{
    const RectListCornerSelection sel = SelectRectListCornerClipSpace(inPos[0], inPos[1], inPos[2]);
    const RectListFloat4& vc = inPos[sel.corner];
    const RectListFloat4& va = inPos[sel.diagA];
    const RectListFloat4& vb = inPos[sel.diagB];
    outStripPos[0] = vc;
    outStripPos[1] = va;
    outStripPos[2] = vb;
    outStripPos[3] = SynthesizeRectListFourthVertexFloat4(vc, va, vb);
    if (outSelection) {
        *outSelection = sel;
    }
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

// Convenience wrapper: parses VS OSG1, optionally annotates PS nointerpolation
// modes, and synthesizes the matching gs_6_0 DXIL bytecode.
[[nodiscard]] bool SynthesizeRectListGsForShaders(
    std::span<const uint8_t> vsDxil,
    std::span<const uint8_t> psDxil,
    std::vector<uint8_t>& outDxil,
    uint64_t* outSignatureHash = nullptr) noexcept;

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

struct RectListGsStats {
    uint64_t cacheHits = 0ull;
    uint64_t cacheMisses = 0ull;
    uint64_t synthesisFailures = 0ull;
    size_t cachedShaders = 0u;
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

    // Optional hook to register an external/pre-compiled GS blob for a known
    // signature hash (e.g., if a future PCSH pack provides prebuilt rect GS).
    bool RegisterExternal(uint64_t signatureHash, std::vector<uint8_t> gsDxil) noexcept;

    void Clear() noexcept;
    [[nodiscard]] RectListGsStats Stats() const noexcept;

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

// Builds a D3D12_PIPELINE_STATE_STREAM_DESC containing VS, optional PS, and
// desc.GS (plus optional DepthStencil1) for RECTLIST stream PSO creation and
// TranslatedPipelineLibrary::TryLoadPipeline / FingerprintStreamDesc.
[[nodiscard]] bool BuildRectListGraphicsPipelineStream(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
    bool useDepthStencil1,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    std::array<std::byte, 1024u>& outStorage,
    D3D12_PIPELINE_STATE_STREAM_DESC& outStream) noexcept;

} // namespace pc_compat::translated_gfx
