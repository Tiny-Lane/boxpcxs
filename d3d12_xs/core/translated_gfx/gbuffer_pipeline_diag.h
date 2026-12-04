#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "../../../common/pc_compat_config.h"
#include "../../../common/runtime_context.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pc_compat::d3d12_internal::gbuffer_pipeline_diag {

// Opt-in 1-frame GPU pipeline statistics (D3D12_QUERY_TYPE_PIPELINE_STATISTICS1),
// indirect-argument pre/post-clamp 16-dword readbacks, compute UAV writer dumps,
// and generic direct-bindless PS SRV inspection + 1-texel readbacks.
// Strictly zero-overhead when PC_COMPAT_D3D12_DIAG_GBUFFER_FRAME is unset.

inline bool IsProcessShuttingDown() noexcept
{
    using RtlDllShutdownInProgressFn = BOOLEAN(NTAPI*)();
    static const RtlDllShutdownInProgressFn s_fn = []() noexcept -> RtlDllShutdownInProgressFn {
        const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<RtlDllShutdownInProgressFn>(
                           ::GetProcAddress(ntdll, "RtlDllShutdownInProgress"))
                     : nullptr;
    }();
    return s_fn != nullptr && s_fn() != FALSE;
}

enum class DrawOpKind : uint8_t {
    DrawInstanced = 0u,
    DrawIndexed = 1u,
    DispatchMesh = 2u,
    IndirectDraw = 3u,
    IndirectIndexed = 4u,
    IndirectMesh = 5u,
    IndirectCompute = 6u,
};

inline const char* DrawOpKindName(DrawOpKind k) noexcept
{
    switch (k) {
    case DrawOpKind::DrawInstanced:   return "draw_inst";
    case DrawOpKind::DrawIndexed:     return "draw_idx";
    case DrawOpKind::DispatchMesh:    return "mesh";
    case DrawOpKind::IndirectDraw:    return "ind_draw";
    case DrawOpKind::IndirectIndexed: return "ind_idx";
    case DrawOpKind::IndirectMesh:    return "ind_mesh";
    case DrawOpKind::IndirectCompute: return "ind_cs";
    }
    return "unknown";
}

inline UINT ReadTarget3dFrameEnv() noexcept
{
    wchar_t val[24]{};
    const DWORD n = ::GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_DIAG_GBUFFER_FRAME", val, static_cast<DWORD>(std::size(val)));
    if (n > 0u && n < std::size(val)) {
        const unsigned long parsed = std::wcstoul(val, nullptr, 10);
        if (parsed >= 1ul && parsed <= 100000ul) {
            return static_cast<UINT>(parsed);
        }
    }
    return 0u;
}

inline UINT Target3dFrame() noexcept
{
    if (pc_compat::runtime_context::IsTestProcess()) {
        return ReadTarget3dFrameEnv();
    }
    static const UINT s_frame = ReadTarget3dFrameEnv();
    return s_frame;
}

inline bool IsEnabled() noexcept
{
    return Target3dFrame() != 0u;
}

inline bool IsTypelessDxgiFormat(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC7_TYPELESS:
        return true;
    default:
        return false;
    }
}

// Resolves a concrete single-plane copy format for 1-texel / 1-block GPU readback.
// Prefers resFmt when concrete so CopyTextureRegion always matches the resource's family.
// Maps single-plane color/Hi-Z typeless formats (e.g. R32_TYPELESS) to a same-family
// concrete format while rejecting multi-plane depth-stencil typeless families.
inline DXGI_FORMAT ResolveTexCopyFormat(
    DXGI_FORMAT resFmt, DXGI_FORMAT srvFmt, bool& outIsBc, UINT& outReadBytes) noexcept
{
    outIsBc = false;
    outReadBytes = 0u;
    DXGI_FORMAT fmt = (!IsTypelessDxgiFormat(resFmt) && resFmt != DXGI_FORMAT_UNKNOWN)
        ? resFmt
        : ((!IsTypelessDxgiFormat(srvFmt) && srvFmt != DXGI_FORMAT_UNKNOWN) ? srvFmt : DXGI_FORMAT_UNKNOWN);
    if (fmt == DXGI_FORMAT_UNKNOWN) {
        switch (resFmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: fmt = DXGI_FORMAT_R32G32B32A32_UINT; break;
        case DXGI_FORMAT_R32G32B32_TYPELESS:    fmt = DXGI_FORMAT_R32G32B32_UINT; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: fmt = DXGI_FORMAT_R16G16B16A16_UINT; break;
        case DXGI_FORMAT_R32G32_TYPELESS:       fmt = DXGI_FORMAT_R32G32_UINT; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  fmt = DXGI_FORMAT_R10G10B10A2_UINT; break;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     fmt = DXGI_FORMAT_R8G8B8A8_UINT; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     fmt = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:     fmt = DXGI_FORMAT_B8G8R8X8_UNORM; break;
        case DXGI_FORMAT_R16G16_TYPELESS:       fmt = DXGI_FORMAT_R16G16_UINT; break;
        case DXGI_FORMAT_R32_TYPELESS:          fmt = DXGI_FORMAT_R32_UINT; break;
        case DXGI_FORMAT_R8G8_TYPELESS:         fmt = DXGI_FORMAT_R8G8_UINT; break;
        case DXGI_FORMAT_R16_TYPELESS:          fmt = DXGI_FORMAT_R16_UINT; break;
        case DXGI_FORMAT_R8_TYPELESS:           fmt = DXGI_FORMAT_R8_UINT; break;
        case DXGI_FORMAT_BC1_TYPELESS:          fmt = DXGI_FORMAT_BC1_UNORM; break;
        case DXGI_FORMAT_BC2_TYPELESS:          fmt = DXGI_FORMAT_BC2_UNORM; break;
        case DXGI_FORMAT_BC3_TYPELESS:          fmt = DXGI_FORMAT_BC3_UNORM; break;
        case DXGI_FORMAT_BC4_TYPELESS:          fmt = DXGI_FORMAT_BC4_UNORM; break;
        case DXGI_FORMAT_BC5_TYPELESS:          fmt = DXGI_FORMAT_BC5_UNORM; break;
        case DXGI_FORMAT_BC6H_TYPELESS:         fmt = DXGI_FORMAT_BC6H_UF16; break;
        case DXGI_FORMAT_BC7_TYPELESS:          fmt = DXGI_FORMAT_BC7_UNORM; break;
        default: break;
        }
    }
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        outReadBytes = 16u;
        return fmt;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        outReadBytes = 12u;
        return fmt;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        outReadBytes = 8u;
        return fmt;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        outReadBytes = 4u;
        return fmt;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        outReadBytes = 2u;
        return fmt;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT:
    case DXGI_FORMAT_A8_UNORM:
        outReadBytes = 1u;
        return fmt;
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
        outIsBc = true;
        outReadBytes = 8u;
        return fmt;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        outIsBc = true;
        outReadBytes = 16u;
        return fmt;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

struct DrawMeta {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    DrawOpKind opKind = DrawOpKind::DrawInstanced;
    uint8_t rtCount = 0u;
    uint8_t renderFlags = 0u;
    bool isIndirect = false;
    bool hasCount = false;
    uint16_t rtv0Fmt = 0u;
    uint16_t dsvFmt = 0u;
    uint32_t rtW = 0u;
    uint32_t rtH = 0u;
    uint32_t directX = 0u;
    uint32_t directY = 0u;
    uint32_t directZ = 0u;
    uint32_t maxCount = 0u;
};

struct IndirectBufMeta {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    uint64_t srcResPtr = 0ull;
    uint64_t srcTitleBaseVa = 0ull;
    uint64_t srcOffset = 0ull;
    uint64_t srcWidthBytes = 0ull;
    uint64_t gpuWriteEpoch = 0ull;
    uint64_t aliasResPtr = 0ull;
    uint64_t aliasWriteEpoch = 0ull;
    DrawOpKind opKind = DrawOpKind::IndirectMesh;
    uint8_t rtCount = 0u;
    bool hasCount = false;
    bool isUpload = false;
    bool allowUav = false;
    bool gpuWasWritten = false;
    bool redirectedFromAlias = false;
    uint16_t dsvFmt = 0u;
    uint32_t rtW = 0u;
    uint32_t rtH = 0u;
    uint32_t strideBytes = 0u;
    uint32_t payloadOffset = 0u;
    uint32_t maxCount = 0u;
    uint32_t preCopyBytes = 0u;
    uint32_t postCopyBytes = 0u;
};

struct IndirectBufRecord {
    IndirectBufMeta meta{};
    uint64_t hitCount = 1ull;
    uint32_t preDwords[16]{};
    uint32_t postDwords[16]{};
    uint32_t preCount = 0u;
    uint32_t postCount = 0u;
};

struct CsUavMeta {
    uint64_t csSha64 = 0ull;
    uint64_t resPtr = 0ull;
    uint64_t titleBaseVa = 0ull;
    uint64_t widthBytes = 0ull;
    uint32_t height = 0u;
    uint32_t groupsX = 0u;
    uint32_t groupsY = 0u;
    uint32_t groupsZ = 0u;
    uint32_t copyBytes = 0u;
    uint16_t format = 0u;
    uint16_t mipLevels = 0u;
    uint8_t mipSlice = 0u;
    bool isIndirect = false;
    bool isTexture = false;
    bool usesDirectHeap = false;
    bool hasUnknownBufWrites = false;
    bool hasTexReadback = false;
    bool hasCenterReadback = false;
    uint32_t texReadbackSlot = UINT_MAX;
    uint32_t centerReadbackSlot = UINT_MAX;
    uint32_t texReadBytes = 0u;
};

struct CsUavRecord {
    CsUavMeta meta{};
    uint64_t hitCount = 1ull;
    uint32_t dwords[16]{};
    uint32_t texWords[4]{};
    uint32_t centerTexWords[4]{};
};

enum class CsInputKind : uint8_t {
    IndArg = 0u,
    RootCbv = 1u,
    RootSrv = 2u,
    TableCbv = 3u,
    TableBufSrv = 4u,
    TableTexSrv = 5u,
};

inline const char* CsInputKindName(CsInputKind k) noexcept
{
    switch (k) {
    case CsInputKind::IndArg:      return "ind_arg";
    case CsInputKind::RootCbv:     return "root_cbv";
    case CsInputKind::RootSrv:     return "root_srv";
    case CsInputKind::TableCbv:    return "tbl_cbv";
    case CsInputKind::TableBufSrv: return "tbl_buf";
    case CsInputKind::TableTexSrv: return "tbl_tex";
    default:                       return "unk";
    }
}

struct CsInputMeta {
    uint64_t csSha64 = 0ull;
    uint64_t resPtr = 0ull;
    uint64_t titleVa = 0ull;
    uint64_t byteOffset = 0ull;
    uint64_t widthBytes = 0ull;
    uint32_t height = 0u;
    uint32_t slotIndex = 0u;
    uint32_t copyBytes = 0u;
    uint16_t format = 0u;
    uint16_t srvFormat = 0u;
    uint16_t mipLevels = 0u;
    uint8_t mipSlice = 0u;
    CsInputKind kind = CsInputKind::RootCbv;
    bool hasCpuData = false;
    bool hasTexReadback = false;
    bool hasCenterReadback = false;
    uint32_t texReadbackSlot = UINT_MAX;
    uint32_t centerReadbackSlot = UINT_MAX;
    uint32_t texReadBytes = 0u;
    uint32_t cpuDwords[16]{};
};

struct CsInputRecord {
    CsInputMeta meta{};
    uint64_t hitCount = 1ull;
    uint32_t dwords[16]{};
    uint32_t texWords[4]{};
    uint32_t centerTexWords[4]{};
};

struct BindlessPsSrvMeta {
    uint64_t resPtr = 0ull;
    uint64_t titleBaseVa = 0ull;
    uint32_t slotIndex = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint16_t nativeFmt = 0u;
    uint16_t srvFmt = 0u;
    uint16_t resMips = 0u;
    uint16_t srvMips = 0u;
    uint16_t mostDetailedMip = 0u;
    uint8_t srcKind = 0u; // 0=table, 1=rootConst, 2=cbvDword
    uint8_t tokKind = 0u;
    uint8_t srvDim = 0u;
    bool oobDirect = false;
    bool oobRawBase = false;
    bool gpuWritten = false;
    bool hasTexReadback = false;
    float minLodClamp = 0.0f;
    uint32_t texReadbackSlot = UINT_MAX;
    uint32_t texReadBytes = 0u;
};

struct BindlessPsSrvRecord {
    BindlessPsSrvMeta meta{};
    uint32_t texWords[4]{};
};

struct BindlessPsDrawMeta {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    uint64_t psFeatureMask = 0ull;
    DrawOpKind opKind = DrawOpKind::DrawInstanced;
    uint32_t rtW = 0u;
    uint32_t rtH = 0u;
    uint16_t rtv0Fmt = 0u;
    uint16_t dsvFmt = 0u;
    uint32_t directVisibleCount = 0u;
    uint32_t viewHeapLimit = 0u;
    uint32_t rawViewsBase = 0u;
    uint32_t rootConstCount = 0u;
    uint32_t rootConsts[16]{};
    uint32_t tableCount = 0u;
    uint32_t tableSlots[8]{};
    uint32_t tableHeapIdx[8]{};
    uint32_t cbvSampleCount = 0u;
    uint32_t cbvSampleDwords[16]{};
    uint32_t oobCandidateCount = 0u;
    uint32_t oobCandidates[8]{};
    std::vector<BindlessPsSrvMeta> srvs;
};

struct BindlessPsDrawRecord {
    BindlessPsDrawMeta meta{};
    std::vector<BindlessPsSrvRecord> srvs;
    uint64_t hitCount = 1ull;
};

struct AggKey {
    uint64_t primarySha64 = 0ull;
    uint64_t psSha64 = 0ull;
    uint8_t opKind = 0u;
    uint8_t rtCount = 0u;
    uint8_t renderFlags = 0u;
    uint16_t rtv0Fmt = 0u;
    uint16_t dsvFmt = 0u;

    bool operator==(const AggKey& o) const noexcept = default;
};

struct AggKeyHash {
    size_t operator()(const AggKey& k) const noexcept
    {
        uint64_t h = k.primarySha64 ^ (k.psSha64 * 0x9E3779B97F4A7C15ull);
        h ^= (static_cast<uint64_t>(k.opKind) << 0u) |
             (static_cast<uint64_t>(k.rtCount) << 8u) |
             (static_cast<uint64_t>(k.renderFlags) << 16u) |
             (static_cast<uint64_t>(k.rtv0Fmt) << 24u) |
             (static_cast<uint64_t>(k.dsvFmt) << 40u);
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 33u;
        return static_cast<size_t>(h);
    }
};

struct IndirectBufKey {
    uint64_t primarySha64 = 0ull;
    uint64_t srcResPtr = 0ull;
    uint64_t srcOffset = 0ull;
    bool operator==(const IndirectBufKey& o) const noexcept = default;
};

struct IndirectBufKeyHash {
    size_t operator()(const IndirectBufKey& k) const noexcept
    {
        uint64_t h = k.primarySha64 ^ (k.srcResPtr * 0x9E3779B97F4A7C15ull) ^ (k.srcOffset * 0xBF58476D1CE4E5B9ull);
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        return static_cast<size_t>(h ^ (h >> 33u));
    }
};

struct CsUavKey {
    uint64_t csSha64 = 0ull;
    uint64_t resPtr = 0ull;
    uint8_t mipSlice = 0u;
    bool operator==(const CsUavKey& o) const noexcept = default;
};

struct CsUavKeyHash {
    size_t operator()(const CsUavKey& k) const noexcept
    {
        uint64_t h = k.csSha64 ^ (k.resPtr * 0x9E3779B97F4A7C15ull) ^ (static_cast<uint64_t>(k.mipSlice) << 56u);
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        return static_cast<size_t>(h ^ (h >> 33u));
    }
};

struct CsInputKey {
    uint64_t csSha64 = 0ull;
    uint64_t resPtr = 0ull;
    uint64_t byteOffset = 0ull;
    uint32_t slotIndex = 0u;
    uint8_t kind = 0u;
    uint8_t mipSlice = 0u;
    bool operator==(const CsInputKey& o) const noexcept = default;
};

struct CsInputKeyHash {
    size_t operator()(const CsInputKey& k) const noexcept
    {
        uint64_t h = k.csSha64 ^ (k.resPtr * 0x9E3779B97F4A7C15ull) ^ (k.byteOffset * 0xBF58476D1CE4E5B9ull);
        h ^= (static_cast<uint64_t>(k.slotIndex) << 16u) ^
             (static_cast<uint64_t>(k.kind) << 8u) ^
             static_cast<uint64_t>(k.mipSlice);
        h ^= h >> 33u;
        h *= 0xFF51AFD7ED558CCDull;
        return static_cast<size_t>(h ^ (h >> 33u));
    }
};

struct AggStats {
    uint64_t draws = 0ull;
    uint64_t zeroArgDraws = 0ull;
    uint64_t nonZeroArgDraws = 0ull;
    uint64_t sumArg0 = 0ull;
    uint64_t sumArg1 = 0ull;
    uint64_t sumArg2 = 0ull;
    uint64_t sumCount = 0ull;
    uint64_t maxArg0 = 0ull;
    uint64_t sumIaVerts = 0ull;
    uint64_t sumIaPrims = 0ull;
    uint64_t sumVs = 0ull;
    uint64_t sumMs = 0ull;
    uint64_t sumMsPrim = 0ull;
    uint64_t sumCInv = 0ull;
    uint64_t sumCPrim = 0ull;
    uint64_t sumPs = 0ull;
    uint64_t drawsMsNoPrim = 0ull;
    uint64_t drawsCInvNoCPrim = 0ull;
    uint64_t drawsCPrimNoPs = 0ull;
    uint64_t drawsWithPs = 0ull;
    uint32_t sampleRtW = 0u;
    uint32_t sampleRtH = 0u;
    uint32_t sampleArgs[6]{};
};

class Aggregator final {
public:
    static constexpr size_t kMaxAggIndirectBufs = 1536u;
    static constexpr size_t kMaxAggCsUavs = 1024u;
    static constexpr size_t kMaxAggBindlessPs = 32u;
    static constexpr size_t kMaxAggCsInputs = 1024u;

    static Aggregator& Instance() noexcept
    {
        static auto* s_inst = new Aggregator();
        return *s_inst;
    }

    void ResetForTests() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        groups_.clear();
        indirectBufs_.clear();
        csUavs_.clear();
        bindlessPs_.clear();
        csInputs_.clear();
        capturedFrame_ = 0u;
        usedStats1_ = false;
        dirty_ = false;
        retiredLists_ = 0ull;
        totalDraws_ = 0ull;
        skippedUnexecuted_ = 0ull;
    }

    void Absorb(
        UINT frame3d,
        bool usedStats1,
        const DrawMeta* metas,
        size_t drawCount,
        const uint8_t* statsBytes,
        size_t statStride,
        const uint32_t* argSlots,
        const IndirectBufMeta* indirectMetas = nullptr,
        size_t indirectCount = 0u,
        const uint8_t* indirectSnapBytes = nullptr,
        size_t indirectSnapStride = 0u,
        const CsUavMeta* csUavMetas = nullptr,
        size_t csUavCount = 0u,
        const uint8_t* csUavSnapBytes = nullptr,
        size_t csUavSnapStride = 0u,
        const BindlessPsDrawMeta* bindlessDraws = nullptr,
        size_t bindlessDrawCount = 0u,
        const uint8_t* texReadbackBytes = nullptr,
        size_t texReadbackStride = 0u,
        UINT texReadbackCount = 0u,
        const CsInputMeta* csInputMetas = nullptr,
        size_t csInputCount = 0u,
        const uint8_t* csInputSnapBytes = nullptr,
        size_t csInputSnapStride = 0u) noexcept
    try
    {
        if (drawCount == 0u && indirectCount == 0u && csUavCount == 0u &&
            bindlessDrawCount == 0u && csInputCount == 0u) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        capturedFrame_ = frame3d;
        usedStats1_ = usedStats1_ || usedStats1;
        ++retiredLists_;

        if (drawCount > 0u && metas && statsBytes) {
            uint64_t firstQword = UINT64_MAX;
            std::memcpy(&firstQword, statsBytes, sizeof(firstQword));
            if (firstQword == UINT64_MAX) {
                ++skippedUnexecuted_;
                return;
            }
            for (size_t i = 0u; i < drawCount; ++i) {
                uint64_t q0 = UINT64_MAX;
                std::memcpy(&q0, statsBytes + i * statStride, sizeof(q0));
                if (q0 == UINT64_MAX) {
                    ++skippedUnexecuted_;
                    return;
                }
                uint64_t iaVerts = 0ull, iaPrims = 0ull, vsInv = 0ull;
                uint64_t cInv = 0ull, cPrim = 0ull, psInv = 0ull;
                uint64_t msInv = 0ull, msPrim = 0ull;
                if (usedStats1) {
                    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 s1{};
                    std::memcpy(&s1, statsBytes + i * statStride, sizeof(s1));
                    iaVerts = s1.IAVertices;
                    iaPrims = s1.IAPrimitives;
                    vsInv = s1.VSInvocations;
                    cInv = s1.CInvocations;
                    cPrim = s1.CPrimitives;
                    psInv = s1.PSInvocations;
                    msInv = s1.MSInvocations;
                    msPrim = s1.MSPrimitives;
                } else {
                    D3D12_QUERY_DATA_PIPELINE_STATISTICS s0{};
                    std::memcpy(&s0, statsBytes + i * statStride, sizeof(s0));
                    iaVerts = s0.IAVertices;
                    iaPrims = s0.IAPrimitives;
                    vsInv = s0.VSInvocations;
                    cInv = s0.CInvocations;
                    cPrim = s0.CPrimitives;
                    psInv = s0.PSInvocations;
                }

                const DrawMeta& m = metas[i];
                uint32_t a[6]{};
                if (m.isIndirect && argSlots) {
                    std::memcpy(a, argSlots + i * 6u, sizeof(a));
                } else {
                    a[0] = m.directX;
                    a[1] = m.directY;
                    a[2] = m.directZ;
                    a[5] = 1u;
                }
                const bool isMeshOp =
                    (m.opKind == DrawOpKind::DispatchMesh || m.opKind == DrawOpKind::IndirectMesh);
                bool zeroArg = false;
                if (m.isIndirect && m.hasCount && a[5] == 0u) {
                    zeroArg = true;
                } else if (isMeshOp) {
                    zeroArg = (a[0] == 0u || a[1] == 0u || a[2] == 0u);
                } else {
                    zeroArg = (a[0] == 0u || a[1] == 0u);
                }

                AggKey key{};
                key.primarySha64 = m.primarySha64;
                key.psSha64 = m.psSha64;
                key.opKind = static_cast<uint8_t>(m.opKind);
                key.rtCount = m.rtCount;
                key.renderFlags = m.renderFlags;
                key.rtv0Fmt = m.rtv0Fmt;
                key.dsvFmt = m.dsvFmt;

                auto& agg = groups_[key];
                if (agg.draws == 0ull) {
                    agg.sampleRtW = m.rtW;
                    agg.sampleRtH = m.rtH;
                    std::memcpy(agg.sampleArgs, a, sizeof(a));
                }
                ++agg.draws;
                ++totalDraws_;
                if (zeroArg) {
                    ++agg.zeroArgDraws;
                } else {
                    ++agg.nonZeroArgDraws;
                    if (agg.sampleArgs[0] == 0u && a[0] != 0u) {
                        std::memcpy(agg.sampleArgs, a, sizeof(a));
                    }
                }
                agg.sumArg0 += a[0];
                agg.sumArg1 += a[1];
                agg.sumArg2 += a[2];
                agg.sumCount += m.hasCount ? a[5] : m.maxCount;
                if (a[0] > agg.maxArg0) {
                    agg.maxArg0 = a[0];
                }
                agg.sumIaVerts += iaVerts;
                agg.sumIaPrims += iaPrims;
                agg.sumVs += vsInv;
                agg.sumMs += msInv;
                agg.sumMsPrim += msPrim;
                agg.sumCInv += cInv;
                agg.sumCPrim += cPrim;
                agg.sumPs += psInv;
                if (msInv > 0ull && msPrim == 0ull) ++agg.drawsMsNoPrim;
                if (cInv > 0ull && cPrim == 0ull) ++agg.drawsCInvNoCPrim;
                if (cPrim > 0ull && psInv == 0ull) ++agg.drawsCPrimNoPs;
                if (psInv > 0ull) ++agg.drawsWithPs;
            }
        } else {
            // Compute-only list sentinel check: if GPU-copied snapshots exist and every copied
            // dword is still 0xCCCCCCCC, this list was never submitted to the GPU.
            bool anyGpuCopied = false;
            bool anyNonSentinel = false;
            if (csUavMetas && csUavSnapBytes && csUavSnapStride >= 64u) {
                for (size_t i = 0u; i < csUavCount; ++i) {
                    if (csUavMetas[i].copyBytes >= 4u) {
                        anyGpuCopied = true;
                        const uint32_t dwords = (std::min)(csUavMetas[i].copyBytes / 4u, 16u);
                        const auto* p = reinterpret_cast<const uint32_t*>(csUavSnapBytes + i * csUavSnapStride);
                        for (uint32_t d = 0u; d < dwords; ++d) {
                            if (p[d] != 0xCCCCCCCCu) {
                                anyNonSentinel = true;
                                break;
                            }
                        }
                        if (anyNonSentinel) break;
                    }
                }
            }
            if (!anyNonSentinel && indirectMetas && indirectSnapBytes && indirectSnapStride >= 136u) {
                for (size_t i = 0u; i < indirectCount; ++i) {
                    if (indirectMetas[i].preCopyBytes >= 4u) {
                        anyGpuCopied = true;
                        const uint32_t dwords = (std::min)(indirectMetas[i].preCopyBytes / 4u, 16u);
                        const auto* p = reinterpret_cast<const uint32_t*>(indirectSnapBytes + i * indirectSnapStride);
                        for (uint32_t d = 0u; d < dwords; ++d) {
                            if (p[d] != 0xCCCCCCCCu) {
                                anyNonSentinel = true;
                                break;
                            }
                        }
                        if (anyNonSentinel) break;
                    }
                }
            }
            if (!anyNonSentinel && csInputMetas && csInputSnapBytes && csInputSnapStride >= 64u) {
                for (size_t i = 0u; i < csInputCount; ++i) {
                    if (!csInputMetas[i].hasCpuData && csInputMetas[i].copyBytes >= 4u) {
                        anyGpuCopied = true;
                        const uint32_t dwords = (std::min)(csInputMetas[i].copyBytes / 4u, 16u);
                        const auto* p = reinterpret_cast<const uint32_t*>(csInputSnapBytes + i * csInputSnapStride);
                        for (uint32_t d = 0u; d < dwords; ++d) {
                            if (p[d] != 0xCCCCCCCCu) {
                                anyNonSentinel = true;
                                break;
                            }
                        }
                        if (anyNonSentinel) break;
                    }
                }
            }
            if (!anyNonSentinel && texReadbackBytes && texReadbackStride >= 16u && texReadbackCount > 0u) {
                for (UINT t = 0u; t < texReadbackCount; ++t) {
                    anyGpuCopied = true;
                    uint32_t w0 = 0xCCCCCCCCu;
                    std::memcpy(&w0, texReadbackBytes + static_cast<size_t>(t) * texReadbackStride, sizeof(w0));
                    if (w0 != 0xCCCCCCCCu) {
                        anyNonSentinel = true;
                        break;
                    }
                }
            }
            if (anyGpuCopied && !anyNonSentinel) {
                ++skippedUnexecuted_;
                return;
            }
        }

        if (indirectMetas && indirectCount > 0u && indirectSnapBytes && indirectSnapStride >= 136u) {
            for (size_t i = 0u; i < indirectCount; ++i) {
                const auto& m = indirectMetas[i];
                const IndirectBufKey k{m.primarySha64, m.srcResPtr, m.srcOffset};
                auto it = indirectBufs_.find(k);
                const uint8_t* const raw = indirectSnapBytes + i * indirectSnapStride;
                if (it != indirectBufs_.end()) {
                    ++it->second.hitCount;
                    // Prefer replacing an all-zero sample with a non-zero sample if observed.
                    uint32_t newPre0 = 0u;
                    std::memcpy(&newPre0, raw, sizeof(newPre0));
                    if (it->second.preDwords[0] == 0u && newPre0 != 0u) {
                        std::memset(it->second.preDwords, 0, sizeof(it->second.preDwords));
                        std::memset(it->second.postDwords, 0, sizeof(it->second.postDwords));
                        if (m.preCopyBytes > 0u) {
                            std::memcpy(it->second.preDwords, raw, (std::min)(m.preCopyBytes, 64u));
                        }
                        if (m.postCopyBytes > 0u) {
                            std::memcpy(it->second.postDwords, raw + 64u, (std::min)(m.postCopyBytes, 64u));
                        }
                        std::memcpy(&it->second.preCount, raw + 128u, 4u);
                        std::memcpy(&it->second.postCount, raw + 132u, 4u);
                    }
                } else if (indirectBufs_.size() < kMaxAggIndirectBufs) {
                    IndirectBufRecord rec{};
                    rec.meta = m;
                    rec.hitCount = 1ull;
                    if (m.preCopyBytes > 0u) {
                        std::memcpy(rec.preDwords, raw, (std::min)(m.preCopyBytes, 64u));
                    }
                    if (m.postCopyBytes > 0u) {
                        std::memcpy(rec.postDwords, raw + 64u, (std::min)(m.postCopyBytes, 64u));
                    }
                    std::memcpy(&rec.preCount, raw + 128u, 4u);
                    std::memcpy(&rec.postCount, raw + 132u, 4u);
                    indirectBufs_.emplace(k, rec);
                }
            }
        }

        if (csUavMetas && csUavCount > 0u) {
            for (size_t i = 0u; i < csUavCount; ++i) {
                const auto& m = csUavMetas[i];
                const CsUavKey k{m.csSha64, m.resPtr, m.mipSlice};
                auto it = csUavs_.find(k);
                if (it != csUavs_.end()) {
                    ++it->second.hitCount;
                } else if (csUavs_.size() < kMaxAggCsUavs) {
                    CsUavRecord rec{};
                    rec.meta = m;
                    rec.hitCount = 1ull;
                    if (!m.isTexture && m.copyBytes > 0u && csUavSnapBytes && csUavSnapStride >= 64u) {
                        std::memcpy(rec.dwords, csUavSnapBytes + i * csUavSnapStride, (std::min)(m.copyBytes, 64u));
                    }
                    if (m.hasTexReadback && m.texReadBytes > 0u && m.texReadbackSlot < texReadbackCount &&
                        texReadbackBytes && texReadbackStride >= 16u) {
                        std::memcpy(
                            rec.texWords,
                            texReadbackBytes + static_cast<size_t>(m.texReadbackSlot) * texReadbackStride,
                            (std::min)(m.texReadBytes, 16u));
                    }
                    if (m.hasCenterReadback && m.texReadBytes > 0u && m.centerReadbackSlot < texReadbackCount &&
                        texReadbackBytes && texReadbackStride >= 16u) {
                        std::memcpy(
                            rec.centerTexWords,
                            texReadbackBytes + static_cast<size_t>(m.centerReadbackSlot) * texReadbackStride,
                            (std::min)(m.texReadBytes, 16u));
                    }
                    csUavs_.emplace(k, rec);
                }
            }
        }

        if (csInputMetas && csInputCount > 0u) {
            for (size_t i = 0u; i < csInputCount; ++i) {
                const auto& m = csInputMetas[i];
                const CsInputKey k{
                    m.csSha64, m.resPtr, m.byteOffset, m.slotIndex,
                    static_cast<uint8_t>(m.kind), m.mipSlice};
                auto it = csInputs_.find(k);
                if (it != csInputs_.end()) {
                    ++it->second.hitCount;
                } else if (csInputs_.size() < kMaxAggCsInputs) {
                    CsInputRecord rec{};
                    rec.meta = m;
                    rec.hitCount = 1ull;
                    if (m.hasCpuData && m.copyBytes > 0u) {
                        std::memcpy(rec.dwords, m.cpuDwords, (std::min)(m.copyBytes, 64u));
                    } else if (m.copyBytes > 0u && csInputSnapBytes && csInputSnapStride >= 64u) {
                        std::memcpy(rec.dwords, csInputSnapBytes + i * csInputSnapStride, (std::min)(m.copyBytes, 64u));
                    }
                    if (m.hasTexReadback && m.texReadBytes > 0u && m.texReadbackSlot < texReadbackCount &&
                        texReadbackBytes && texReadbackStride >= 16u) {
                        std::memcpy(
                            rec.texWords,
                            texReadbackBytes + static_cast<size_t>(m.texReadbackSlot) * texReadbackStride,
                            (std::min)(m.texReadBytes, 16u));
                    }
                    if (m.hasCenterReadback && m.texReadBytes > 0u && m.centerReadbackSlot < texReadbackCount &&
                        texReadbackBytes && texReadbackStride >= 16u) {
                        std::memcpy(
                            rec.centerTexWords,
                            texReadbackBytes + static_cast<size_t>(m.centerReadbackSlot) * texReadbackStride,
                            (std::min)(m.texReadBytes, 16u));
                    }
                    csInputs_.emplace(k, rec);
                }
            }
        }

        if (bindlessDraws && bindlessDrawCount > 0u) {
            for (size_t i = 0u; i < bindlessDrawCount; ++i) {
                const auto& dm = bindlessDraws[i];
                auto it = bindlessPs_.find(dm.psSha64);
                if (it != bindlessPs_.end()) {
                    ++it->second.hitCount;
                } else if (bindlessPs_.size() < kMaxAggBindlessPs) {
                    BindlessPsDrawRecord rec{};
                    rec.meta = dm;
                    rec.meta.srvs.clear();
                    rec.hitCount = 1ull;
                    rec.srvs.reserve(dm.srvs.size());
                    for (const auto& sm : dm.srvs) {
                        BindlessPsSrvRecord srec{};
                        srec.meta = sm;
                        if (sm.hasTexReadback && sm.texReadBytes > 0u && sm.texReadbackSlot < texReadbackCount &&
                            texReadbackBytes && texReadbackStride >= 16u) {
                            std::memcpy(
                                srec.texWords,
                                texReadbackBytes + static_cast<size_t>(sm.texReadbackSlot) * texReadbackStride,
                                (std::min)(sm.texReadBytes, 16u));
                        }
                        rec.srvs.push_back(srec);
                    }
                    bindlessPs_.emplace(dm.psSha64, std::move(rec));
                }
            }
        }

        dirty_ = true;
    }
    catch (...) {
    }

    std::string FormatReportText() noexcept
    try
    {
        std::vector<std::pair<AggKey, AggStats>> rows;
        std::vector<IndirectBufRecord> indRows;
        std::vector<CsUavRecord> csRows;
        std::vector<BindlessPsDrawRecord> psRows;
        std::vector<CsInputRecord> csInRows;
        UINT frame3d = 0u;
        bool usedStats1 = false;
        uint64_t retiredLists = 0ull;
        uint64_t totalDraws = 0ull;
        uint64_t skippedUnexec = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            frame3d = capturedFrame_ ? capturedFrame_ : Target3dFrame();
            usedStats1 = usedStats1_;
            retiredLists = retiredLists_;
            totalDraws = totalDraws_;
            skippedUnexec = skippedUnexecuted_;
            rows.reserve(groups_.size());
            for (const auto& kv : groups_) rows.push_back(kv);
            indRows.reserve(indirectBufs_.size());
            for (const auto& kv : indirectBufs_) indRows.push_back(kv.second);
            csRows.reserve(csUavs_.size());
            for (const auto& kv : csUavs_) csRows.push_back(kv.second);
            psRows.reserve(bindlessPs_.size());
            for (const auto& kv : bindlessPs_) psRows.push_back(kv.second);
            csInRows.reserve(csInputs_.size());
            for (const auto& kv : csInputs_) csInRows.push_back(kv.second);
        }
        return FormatReportTextFromSnapshots(
            frame3d, usedStats1, retiredLists, totalDraws, skippedUnexec,
            rows, indRows, csRows, psRows, csInRows);
    }
    catch (...) {
        return {};
    }

    void FlushReport(bool forceWrite = false) noexcept
    try
    {
        if (!IsEnabled()) {
            return;
        }
        std::vector<std::pair<AggKey, AggStats>> rows;
        std::vector<IndirectBufRecord> indRows;
        std::vector<CsUavRecord> csRows;
        std::vector<BindlessPsDrawRecord> psRows;
        std::vector<CsInputRecord> csInRows;
        UINT frame3d = 0u;
        bool usedStats1 = false;
        uint64_t retiredLists = 0ull;
        uint64_t totalDraws = 0ull;
        uint64_t skippedUnexec = 0ull;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!forceWrite && !dirty_) {
                return;
            }
            const bool anyData = totalDraws_ != 0ull || !indirectBufs_.empty() ||
                !csUavs_.empty() || !bindlessPs_.empty() || !csInputs_.empty();
            if (!anyData && !forceWrite) {
                return;
            }
            dirty_ = false;
            frame3d = capturedFrame_ ? capturedFrame_ : Target3dFrame();
            usedStats1 = usedStats1_;
            retiredLists = retiredLists_;
            totalDraws = totalDraws_;
            skippedUnexec = skippedUnexecuted_;
            rows.reserve(groups_.size());
            for (const auto& kv : groups_) rows.push_back(kv);
            indRows.reserve(indirectBufs_.size());
            for (const auto& kv : indirectBufs_) indRows.push_back(kv.second);
            csRows.reserve(csUavs_.size());
            for (const auto& kv : csUavs_) csRows.push_back(kv.second);
            psRows.reserve(bindlessPs_.size());
            for (const auto& kv : bindlessPs_) psRows.push_back(kv.second);
            csInRows.reserve(csInputs_.size());
            for (const auto& kv : csInputs_) csInRows.push_back(kv.second);
        }

        std::wstring outPath = ResolveOutputPath(frame3d);
        if (outPath.empty()) {
            return;
        }

        const std::string text = FormatReportTextFromSnapshots(
            frame3d, usedStats1, retiredLists, totalDraws, skippedUnexec,
            rows, indRows, csRows, psRows, csInRows);

        const std::wstring tmpPath = outPath + L".tmp";
        HANDLE h = ::CreateFileW(
            tmpPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            const BOOL ok = ::WriteFile(
                h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
            ::CloseHandle(h);
            if (ok && written == text.size()) {
                ::MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            } else {
                ::DeleteFileW(tmpPath.c_str());
            }
        }
    }
    catch (...) {
    }

private:
    static bool VaRangesOverlap(uint64_t aBase, uint64_t aBytes, uint64_t bBase, uint64_t bBytes) noexcept
    {
        if (aBase == 0ull || bBase == 0ull || aBytes == 0ull || bBytes == 0ull) {
            return false;
        }
        const uint64_t aEnd = (aBytes > UINT64_MAX - aBase) ? UINT64_MAX : (aBase + aBytes);
        const uint64_t bEnd = (bBytes > UINT64_MAX - bBase) ? UINT64_MAX : (bBase + bBytes);
        return aBase < bEnd && bBase < aEnd;
    }

    static void AppendDwordsHex(std::string& out, const uint32_t* dwords, uint32_t byteCount)
    {
        const uint32_t count = (std::min)((byteCount + 3u) / 4u, 16u);
        char num[16]{};
        for (uint32_t i = 0u; i < count; ++i) {
            if (i > 0u) out.push_back(',');
            const int len = std::snprintf(num, sizeof(num), "%08X", dwords[i]);
            if (len > 0) {
                out.append(num, (std::min)(static_cast<size_t>(len), sizeof(num) - 1u));
            }
        }
    }

    static bool IsR32FloatFamily(uint16_t fmt) noexcept
    {
        return fmt == static_cast<uint16_t>(DXGI_FORMAT_R32_TYPELESS) ||
               fmt == static_cast<uint16_t>(DXGI_FORMAT_R32_FLOAT);
    }

    static std::string FormatReportTextFromSnapshots(
        UINT frame3d,
        bool usedStats1,
        uint64_t retiredLists,
        uint64_t totalDraws,
        uint64_t skippedUnexec,
        std::vector<std::pair<AggKey, AggStats>>& rows,
        std::vector<IndirectBufRecord>& indRows,
        std::vector<CsUavRecord>& csRows,
        std::vector<BindlessPsDrawRecord>& psRows,
        std::vector<CsInputRecord>& csInRows)
    {
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            if (a.first.rtCount != b.first.rtCount) return a.first.rtCount > b.first.rtCount;
            if (a.second.draws != b.second.draws) return a.second.draws > b.second.draws;
            return a.first.primarySha64 < b.first.primarySha64;
        });

        uint64_t totZeroArg = 0ull, totMs = 0ull, totMsPrim = 0ull;
        uint64_t totVs = 0ull, totCInv = 0ull, totCPrim = 0ull, totPs = 0ull;
        uint64_t totMsNoPrim = 0ull, totCInvNoCPrim = 0ull, totCPrimNoPs = 0ull;
        for (const auto& [k, s] : rows) {
            (void)k;
            totZeroArg += s.zeroArgDraws;
            totVs += s.sumVs;
            totMs += s.sumMs;
            totMsPrim += s.sumMsPrim;
            totCInv += s.sumCInv;
            totCPrim += s.sumCPrim;
            totPs += s.sumPs;
            totMsNoPrim += s.drawsMsNoPrim;
            totCInvNoCPrim += s.drawsCInvNoCPrim;
            totCPrimNoPs += s.drawsCPrimNoPs;
        }

        std::string text;
        text.reserve(rows.size() * 256u + indRows.size() * 320u + csRows.size() * 256u +
                     psRows.size() * 512u + csInRows.size() * 256u + 512u);
        char buf[1024]{};
        auto appendFmt = [&](int n) {
            if (n > 0) {
                text.append(buf, (std::min)(static_cast<size_t>(n), sizeof(buf) - 1u));
            }
        };

        appendFmt(std::snprintf(
            buf, sizeof(buf),
            "[pc_compat][gbuffer_diag] frame3d=%u stats1=%u lists=%llu draws=%llu groups=%zu "
            "skippedUnexec=%llu zeroArgDraws=%llu msNoPrim=%llu cInvNoCPrim=%llu cPrimNoPs=%llu "
            "totals(vs=%llu ms=%llu msPrim=%llu cInv=%llu cPrim=%llu ps=%llu) "
            "extras(indBufs=%zu csUavs=%zu bindlessPs=%zu csInputs=%zu)\n",
            frame3d, usedStats1 ? 1u : 0u,
            static_cast<unsigned long long>(retiredLists),
            static_cast<unsigned long long>(totalDraws),
            rows.size(),
            static_cast<unsigned long long>(skippedUnexec),
            static_cast<unsigned long long>(totZeroArg),
            static_cast<unsigned long long>(totMsNoPrim),
            static_cast<unsigned long long>(totCInvNoCPrim),
            static_cast<unsigned long long>(totCPrimNoPs),
            static_cast<unsigned long long>(totVs),
            static_cast<unsigned long long>(totMs),
            static_cast<unsigned long long>(totMsPrim),
            static_cast<unsigned long long>(totCInv),
            static_cast<unsigned long long>(totCPrim),
            static_cast<unsigned long long>(totPs),
            indRows.size(), csRows.size(), psRows.size(), csInRows.size()));

        for (const auto& [k, s] : rows) {
            appendFmt(std::snprintf(
                buf, sizeof(buf),
                "[pc_compat][gbuffer_diag_group] op=%s sha=%016llX ps=%016llX "
                "rt=%u(fmt0=%u dsv=%u %ux%u) flags=0x%02X draws=%llu(zArg=%llu nzArg=%llu) "
                "argSum=(%llu,%llu,%llu cnt=%llu max0=%llu sample=%u,%u,%u,%u,%u cnt=%u) "
                "stats(iaV=%llu iaP=%llu vs=%llu ms=%llu msP=%llu cInv=%llu cP=%llu ps=%llu) "
                "drop(msNoP=%llu cNoP=%llu cNoPs=%llu psOk=%llu)\n",
                DrawOpKindName(static_cast<DrawOpKind>(k.opKind)),
                static_cast<unsigned long long>(k.primarySha64),
                static_cast<unsigned long long>(k.psSha64),
                static_cast<unsigned>(k.rtCount),
                static_cast<unsigned>(k.rtv0Fmt),
                static_cast<unsigned>(k.dsvFmt),
                static_cast<unsigned>(s.sampleRtW),
                static_cast<unsigned>(s.sampleRtH),
                static_cast<unsigned>(k.renderFlags),
                static_cast<unsigned long long>(s.draws),
                static_cast<unsigned long long>(s.zeroArgDraws),
                static_cast<unsigned long long>(s.nonZeroArgDraws),
                static_cast<unsigned long long>(s.sumArg0),
                static_cast<unsigned long long>(s.sumArg1),
                static_cast<unsigned long long>(s.sumArg2),
                static_cast<unsigned long long>(s.sumCount),
                static_cast<unsigned long long>(s.maxArg0),
                s.sampleArgs[0], s.sampleArgs[1], s.sampleArgs[2],
                s.sampleArgs[3], s.sampleArgs[4], s.sampleArgs[5],
                static_cast<unsigned long long>(s.sumIaVerts),
                static_cast<unsigned long long>(s.sumIaPrims),
                static_cast<unsigned long long>(s.sumVs),
                static_cast<unsigned long long>(s.sumMs),
                static_cast<unsigned long long>(s.sumMsPrim),
                static_cast<unsigned long long>(s.sumCInv),
                static_cast<unsigned long long>(s.sumCPrim),
                static_cast<unsigned long long>(s.sumPs),
                static_cast<unsigned long long>(s.drawsMsNoPrim),
                static_cast<unsigned long long>(s.drawsCInvNoCPrim),
                static_cast<unsigned long long>(s.drawsCPrimNoPs),
                static_cast<unsigned long long>(s.drawsWithPs)));
        }

        if (!indRows.empty()) {
            std::sort(indRows.begin(), indRows.end(), [](const auto& a, const auto& b) {
                if (a.meta.rtCount != b.meta.rtCount) return a.meta.rtCount > b.meta.rtCount;
                if (a.hitCount != b.hitCount) return a.hitCount > b.hitCount;
                if (a.meta.primarySha64 != b.meta.primarySha64) return a.meta.primarySha64 < b.meta.primarySha64;
                return a.meta.srcOffset < b.meta.srcOffset;
            });
            for (const auto& r : indRows) {
                const auto& m = r.meta;
                UINT csSameRes = 0u;
                UINT csOverlapVa = 0u;
                for (const auto& c : csRows) {
                    if (c.meta.isTexture || c.meta.resPtr == 0ull) continue;
                    if (c.meta.resPtr == m.srcResPtr) {
                        ++csSameRes;
                    } else if (VaRangesOverlap(
                                   m.srcTitleBaseVa, m.srcWidthBytes,
                                   c.meta.titleBaseVa, c.meta.widthBytes)) {
                        ++csOverlapVa;
                    }
                }
                appendFmt(std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat][gbuffer_diag_indirect_buf] op=%s sha=%016llX ps=%016llX "
                    "rt=%u(dsv=%u %ux%u) hits=%llu src=0x%llX va=0x%llX+0x%llX w=%llu "
                    "stride=%u payOff=%u max=%u up=%u uav=%u gpuW=%u(ep=%llu) "
                    "alias=0x%llX(ep=%llu redir=%u) csW=(same=%u ovVa=%u) cnt=(%u->%u) pre[%uB]=",
                    DrawOpKindName(m.opKind),
                    static_cast<unsigned long long>(m.primarySha64),
                    static_cast<unsigned long long>(m.psSha64),
                    static_cast<unsigned>(m.rtCount),
                    static_cast<unsigned>(m.dsvFmt),
                    static_cast<unsigned>(m.rtW),
                    static_cast<unsigned>(m.rtH),
                    static_cast<unsigned long long>(r.hitCount),
                    static_cast<unsigned long long>(m.srcResPtr),
                    static_cast<unsigned long long>(m.srcTitleBaseVa),
                    static_cast<unsigned long long>(m.srcOffset),
                    static_cast<unsigned long long>(m.srcWidthBytes),
                    m.strideBytes, m.payloadOffset, m.maxCount,
                    m.isUpload ? 1u : 0u, m.allowUav ? 1u : 0u,
                    m.gpuWasWritten ? 1u : 0u,
                    static_cast<unsigned long long>(m.gpuWriteEpoch),
                    static_cast<unsigned long long>(m.aliasResPtr),
                    static_cast<unsigned long long>(m.aliasWriteEpoch),
                    m.redirectedFromAlias ? 1u : 0u,
                    csSameRes, csOverlapVa,
                    m.hasCount ? r.preCount : 0u,
                    m.hasCount ? r.postCount : 0u,
                    m.preCopyBytes));
                AppendDwordsHex(text, r.preDwords, m.preCopyBytes);
                appendFmt(std::snprintf(buf, sizeof(buf), " post[%uB]=", m.postCopyBytes));
                AppendDwordsHex(text, r.postDwords, m.postCopyBytes);
                text.push_back('\n');
            }
        }

        if (!csRows.empty()) {
            std::sort(csRows.begin(), csRows.end(), [](const auto& a, const auto& b) {
                if (a.meta.isTexture != b.meta.isTexture) return !a.meta.isTexture;
                if (a.hitCount != b.hitCount) return a.hitCount > b.hitCount;
                if (a.meta.csSha64 != b.meta.csSha64) return a.meta.csSha64 < b.meta.csSha64;
                return a.meta.resPtr < b.meta.resPtr;
            });
            for (const auto& c : csRows) {
                const auto& m = c.meta;
                UINT indSameRes = 0u;
                UINT indOverlapVa = 0u;
                if (!m.isTexture && m.resPtr != 0ull) {
                    for (const auto& ir : indRows) {
                        if (ir.meta.srcResPtr == m.resPtr) {
                            ++indSameRes;
                        } else if (VaRangesOverlap(
                                       m.titleBaseVa, m.widthBytes,
                                       ir.meta.srcTitleBaseVa, ir.meta.srcWidthBytes)) {
                            ++indOverlapVa;
                        }
                    }
                }
                appendFmt(std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat][gbuffer_diag_cs_uav] cs=%016llX grp=(%u,%u,%u) hits=%llu "
                    "ind=%u dirHeap=%u unkBufW=%u kind=%s res=0x%llX va=0x%llX "
                    "size=%llux%u fmt=%u mips=%u(s=%u) indCons=(same=%u ovVa=%u)",
                    static_cast<unsigned long long>(m.csSha64),
                    m.groupsX, m.groupsY, m.groupsZ,
                    static_cast<unsigned long long>(c.hitCount),
                    m.isIndirect ? 1u : 0u,
                    m.usesDirectHeap ? 1u : 0u,
                    m.hasUnknownBufWrites ? 1u : 0u,
                    m.isTexture ? "tex" : (m.resPtr != 0ull ? "buf" : "bindless_only"),
                    static_cast<unsigned long long>(m.resPtr),
                    static_cast<unsigned long long>(m.titleBaseVa),
                    static_cast<unsigned long long>(m.widthBytes),
                    m.height,
                    static_cast<unsigned>(m.format),
                    static_cast<unsigned>(m.mipLevels),
                    static_cast<unsigned>(m.mipSlice),
                    indSameRes, indOverlapVa));
                if (!m.isTexture && m.copyBytes > 0u) {
                    appendFmt(std::snprintf(buf, sizeof(buf), " data[%uB]=", m.copyBytes));
                    AppendDwordsHex(text, c.dwords, m.copyBytes);
                } else if (m.hasTexReadback && m.texReadBytes > 0u) {
                    appendFmt(std::snprintf(
                        buf, sizeof(buf), " tex0[%uB]=%08X,%08X,%08X,%08X",
                        m.texReadBytes, c.texWords[0], c.texWords[1], c.texWords[2], c.texWords[3]));
                    if (m.hasCenterReadback) {
                        appendFmt(std::snprintf(
                            buf, sizeof(buf), " texc=%08X,%08X,%08X,%08X",
                            c.centerTexWords[0], c.centerTexWords[1],
                            c.centerTexWords[2], c.centerTexWords[3]));
                    }
                    if (IsR32FloatFamily(m.format)) {
                        const float f0 = std::bit_cast<float>(c.texWords[0]);
                        appendFmt(std::snprintf(buf, sizeof(buf), " f0=%.6g", static_cast<double>(f0)));
                        if (m.hasCenterReadback) {
                            const float fc = std::bit_cast<float>(c.centerTexWords[0]);
                            appendFmt(std::snprintf(buf, sizeof(buf), " fc=%.6g", static_cast<double>(fc)));
                        }
                    }
                }
                text.push_back('\n');
            }
        }

        if (!csInRows.empty()) {
            std::sort(csInRows.begin(), csInRows.end(), [](const auto& a, const auto& b) {
                if (a.meta.csSha64 != b.meta.csSha64) return a.meta.csSha64 < b.meta.csSha64;
                if (a.meta.kind != b.meta.kind) return static_cast<uint8_t>(a.meta.kind) < static_cast<uint8_t>(b.meta.kind);
                if (a.meta.slotIndex != b.meta.slotIndex) return a.meta.slotIndex < b.meta.slotIndex;
                return a.meta.byteOffset < b.meta.byteOffset;
            });
            for (const auto& ci : csInRows) {
                const auto& m = ci.meta;
                appendFmt(std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat][gbuffer_diag_cs_input] cs=%016llX kind=%s slot=%u hits=%llu "
                    "res=0x%llX va=0x%llX+0x%llX size=%llux%u fmt=(nat=%u srv=%u) mips=%u(s=%u) cpu=%u",
                    static_cast<unsigned long long>(m.csSha64),
                    CsInputKindName(m.kind),
                    m.slotIndex,
                    static_cast<unsigned long long>(ci.hitCount),
                    static_cast<unsigned long long>(m.resPtr),
                    static_cast<unsigned long long>(m.titleVa),
                    static_cast<unsigned long long>(m.byteOffset),
                    static_cast<unsigned long long>(m.widthBytes),
                    m.height,
                    static_cast<unsigned>(m.format),
                    static_cast<unsigned>(m.srvFormat),
                    static_cast<unsigned>(m.mipLevels),
                    static_cast<unsigned>(m.mipSlice),
                    m.hasCpuData ? 1u : 0u));
                if (m.kind == CsInputKind::TableTexSrv) {
                    if (m.hasTexReadback && m.texReadBytes > 0u) {
                        appendFmt(std::snprintf(
                            buf, sizeof(buf), " tex0[%uB]=%08X,%08X,%08X,%08X",
                            m.texReadBytes, ci.texWords[0], ci.texWords[1],
                            ci.texWords[2], ci.texWords[3]));
                        if (m.hasCenterReadback) {
                            appendFmt(std::snprintf(
                                buf, sizeof(buf), " texc=%08X,%08X,%08X,%08X",
                                ci.centerTexWords[0], ci.centerTexWords[1],
                                ci.centerTexWords[2], ci.centerTexWords[3]));
                        }
                        if (IsR32FloatFamily(m.format) || IsR32FloatFamily(m.srvFormat)) {
                            const float f0 = std::bit_cast<float>(ci.texWords[0]);
                            appendFmt(std::snprintf(buf, sizeof(buf), " f0=%.6g", static_cast<double>(f0)));
                            if (m.hasCenterReadback) {
                                const float fc = std::bit_cast<float>(ci.centerTexWords[0]);
                                appendFmt(std::snprintf(buf, sizeof(buf), " fc=%.6g", static_cast<double>(fc)));
                            }
                        }
                    }
                } else if (m.copyBytes > 0u) {
                    appendFmt(std::snprintf(buf, sizeof(buf), " data[%uB]=", m.copyBytes));
                    AppendDwordsHex(text, ci.dwords, m.copyBytes);
                }
                text.push_back('\n');
            }
        }

        if (!psRows.empty()) {
            std::sort(psRows.begin(), psRows.end(), [](const auto& a, const auto& b) {
                if (a.hitCount != b.hitCount) return a.hitCount > b.hitCount;
                return a.meta.psSha64 < b.meta.psSha64;
            });
            for (const auto& p : psRows) {
                const auto& m = p.meta;
                appendFmt(std::snprintf(
                    buf, sizeof(buf),
                    "[pc_compat][gbuffer_diag_bindless_ps] op=%s sha=%016llX ps=%016llX "
                    "psFeat=0x%llX rt3(%ux%u fmt0=%u dsv=%u) hits=%llu "
                    "heap(directVis=%u viewLim=%u rawBase=%u) srvs=%zu rc[%u]=",
                    DrawOpKindName(m.opKind),
                    static_cast<unsigned long long>(m.primarySha64),
                    static_cast<unsigned long long>(m.psSha64),
                    static_cast<unsigned long long>(m.psFeatureMask),
                    m.rtW, m.rtH,
                    static_cast<unsigned>(m.rtv0Fmt),
                    static_cast<unsigned>(m.dsvFmt),
                    static_cast<unsigned long long>(p.hitCount),
                    m.directVisibleCount, m.viewHeapLimit, m.rawViewsBase,
                    p.srvs.size(), m.rootConstCount));
                AppendDwordsHex(text, m.rootConsts, m.rootConstCount * 4u);
                appendFmt(std::snprintf(buf, sizeof(buf), " tbls[%u]=", m.tableCount));
                for (uint32_t t = 0u; t < m.tableCount && t < 8u; ++t) {
                    if (t > 0u) text.push_back(',');
                    appendFmt(std::snprintf(buf, sizeof(buf), "s%u:%u", m.tableSlots[t], m.tableHeapIdx[t]));
                }
                if (m.cbvSampleCount > 0u) {
                    appendFmt(std::snprintf(buf, sizeof(buf), " cbv[%u]=", m.cbvSampleCount));
                    AppendDwordsHex(text, m.cbvSampleDwords, m.cbvSampleCount * 4u);
                }
                if (m.oobCandidateCount > 0u) {
                    appendFmt(std::snprintf(buf, sizeof(buf), " oobIdx[%u]=", m.oobCandidateCount));
                    for (uint32_t o = 0u; o < m.oobCandidateCount && o < 8u; ++o) {
                        if (o > 0u) text.push_back(',');
                        appendFmt(std::snprintf(buf, sizeof(buf), "%u", m.oobCandidates[o]));
                    }
                }
                text.push_back('\n');

                for (const auto& s : p.srvs) {
                    const auto& sm = s.meta;
                    const char* const srcName =
                        (sm.srcKind == 0u) ? "tbl" : ((sm.srcKind == 1u) ? "rc" : "cbv");
                    const bool allZero = sm.hasTexReadback &&
                        (s.texWords[0] == 0u && s.texWords[1] == 0u &&
                         s.texWords[2] == 0u && s.texWords[3] == 0u);
                    appendFmt(std::snprintf(
                        buf, sizeof(buf),
                        "[pc_compat][gbuffer_diag_bindless_ps_srv] ps=%016llX src=%s slot=%u "
                        "oobDir=%u oobRaw=%u tokK=%u dim=%u res=0x%llX va=0x%llX "
                        "fmt=(nat=%u srv=%u) size=%ux%u mips=(res=%u srv=%u det=%u minLod=%.2f) "
                        "gpuW=%u rb=%u(z=%u %08X,%08X,%08X,%08X)\n",
                        static_cast<unsigned long long>(m.psSha64),
                        srcName, sm.slotIndex,
                        sm.oobDirect ? 1u : 0u,
                        sm.oobRawBase ? 1u : 0u,
                        static_cast<unsigned>(sm.tokKind),
                        static_cast<unsigned>(sm.srvDim),
                        static_cast<unsigned long long>(sm.resPtr),
                        static_cast<unsigned long long>(sm.titleBaseVa),
                        static_cast<unsigned>(sm.nativeFmt),
                        static_cast<unsigned>(sm.srvFmt),
                        sm.width, sm.height,
                        static_cast<unsigned>(sm.resMips),
                        static_cast<unsigned>(sm.srvMips),
                        static_cast<unsigned>(sm.mostDetailedMip),
                        static_cast<double>(sm.minLodClamp),
                        sm.gpuWritten ? 1u : 0u,
                        sm.hasTexReadback ? 1u : 0u,
                        allZero ? 1u : 0u,
                        s.texWords[0], s.texWords[1], s.texWords[2], s.texWords[3]));
                }
            }
        }

        return text;
    }

    static std::wstring ResolveOutputPath(UINT frame3d)
    {
        std::wstring telPath;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_TELEMETRY_FILE", telPath) && !telPath.empty()) {
            return telPath + L".gbuffer_diag.txt";
        }
        std::wstring dir;
        if (pc_compat::ReadEnvString(L"PC_COMPAT_D3D12_CAPTURE_GBUFFER_DIR", dir) && !dir.empty()) {
            wchar_t tail[64]{};
            std::swprintf(tail, std::size(tail), L"\\gbuffer_diag_f%04u.txt", frame3d);
            return dir + tail;
        }
        return {};
    }

    std::mutex mutex_;
    std::unordered_map<AggKey, AggStats, AggKeyHash> groups_;
    std::unordered_map<IndirectBufKey, IndirectBufRecord, IndirectBufKeyHash> indirectBufs_;
    std::unordered_map<CsUavKey, CsUavRecord, CsUavKeyHash> csUavs_;
    std::unordered_map<uint64_t, BindlessPsDrawRecord> bindlessPs_;
    std::unordered_map<CsInputKey, CsInputRecord, CsInputKeyHash> csInputs_;
    UINT capturedFrame_ = 0u;
    bool usedStats1_ = false;
    bool dirty_ = false;
    uint64_t retiredLists_ = 0ull;
    uint64_t totalDraws_ = 0ull;
    uint64_t skippedUnexecuted_ = 0ull;
};

struct DiagLease final : public IUnknown {
    static constexpr UINT kMaxDrawsPerList = 4096u;
    static constexpr UINT kArgSlotDwords = 6u;
    static constexpr UINT kArgSlotBytes = kArgSlotDwords * sizeof(uint32_t);
    static constexpr UINT kMaxIndirectSnapsPerList = 192u;
    static constexpr UINT kIndirectSnapStride = 144u; // 64B pre + 64B post + 4B preCnt + 4B postCnt + 8B pad
    static constexpr UINT kMaxCsUavSnapsPerList = 96u;
    static constexpr UINT kCsUavSnapStride = 64u;
    static constexpr UINT kMaxCsInputSnapsPerList = 128u;
    static constexpr UINT kCsInputSnapStride = 64u;
    static constexpr UINT kMaxTexReadbacksPerList = 192u;
    static constexpr UINT kTexReadbackStride = 512u; // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
    static constexpr UINT kMaxBindlessPsPerList = 16u;

    std::atomic<ULONG> refs{1u};
    UINT frame3d = 0u;
    bool useStats1 = true;
    bool allowQueries = true;
    bool resolved = false;
    UINT statStride = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    UINT64 argBaseOffset = 0ull;
    UINT64 indirectSnapBaseOffset = 0ull;
    UINT64 csUavSnapBaseOffset = 0ull;
    UINT64 csInputSnapBaseOffset = 0ull;
    UINT64 texReadbackBaseOffset = 0ull;
    UINT64 totalReadbackBytes = 0ull;
    UINT texReadbackCount = 0u;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::vector<DrawMeta> metas;
    std::vector<IndirectBufMeta> indirectSnaps;
    std::vector<CsUavMeta> csUavSnaps;
    std::vector<CsInputMeta> csInputSnaps;
    std::vector<BindlessPsDrawMeta> bindlessPsDraws;

    static DiagLease* Create(ID3D12Device* device, UINT frame, bool allowPipelineStats = true) noexcept
    try
    {
        if (!device) return nullptr;
        auto* lease = new (std::nothrow) DiagLease();
        if (!lease) return nullptr;
        lease->frame3d = frame;
        lease->allowQueries = allowPipelineStats;

        UINT64 statsBytes = 0ull;
        if (allowPipelineStats) {
            D3D12_QUERY_HEAP_DESC qhDesc{};
            qhDesc.Count = kMaxDrawsPerList;
            qhDesc.NodeMask = 0u;
            qhDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1;
            lease->useStats1 = true;
            lease->statStride = static_cast<UINT>(sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1));
            if (FAILED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(lease->queryHeap.GetAddressOf())))) {
                qhDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
                lease->useStats1 = false;
                lease->statStride = static_cast<UINT>(sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
                if (FAILED(device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(lease->queryHeap.GetAddressOf())))) {
                    delete lease;
                    return nullptr;
                }
            }
            statsBytes = (static_cast<UINT64>(kMaxDrawsPerList) * lease->statStride + 255ull) & ~255ull;
        } else {
            lease->useStats1 = false;
            lease->statStride = 0u;
        }

        const UINT64 argBytes = allowPipelineStats
            ? ((static_cast<UINT64>(kMaxDrawsPerList) * kArgSlotBytes + 255ull) & ~255ull)
            : 0ull;
        const UINT64 indSnapBytes =
            (static_cast<UINT64>(kMaxIndirectSnapsPerList) * kIndirectSnapStride + 255ull) & ~255ull;
        const UINT64 csSnapBytes =
            (static_cast<UINT64>(kMaxCsUavSnapsPerList) * kCsUavSnapStride + 255ull) & ~255ull;
        const UINT64 csInSnapBytes =
            (static_cast<UINT64>(kMaxCsInputSnapsPerList) * kCsInputSnapStride + 511ull) & ~511ull;
        const UINT64 texBytes = static_cast<UINT64>(kMaxTexReadbacksPerList) * kTexReadbackStride;

        lease->argBaseOffset = statsBytes;
        lease->indirectSnapBaseOffset = (lease->argBaseOffset + argBytes + 255ull) & ~255ull;
        lease->csUavSnapBaseOffset = (lease->indirectSnapBaseOffset + indSnapBytes + 255ull) & ~255ull;
        lease->csInputSnapBaseOffset = (lease->csUavSnapBaseOffset + csSnapBytes + 255ull) & ~255ull;
        lease->texReadbackBaseOffset = (lease->csInputSnapBaseOffset + csInSnapBytes + 511ull) & ~511ull;
        lease->totalReadbackBytes = lease->texReadbackBaseOffset + texBytes;

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = 1u;
        hp.VisibleNodeMask = 1u;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = lease->totalReadbackBytes;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(lease->readback.GetAddressOf())))) {
            delete lease;
            return nullptr;
        }
        const D3D12_RANGE noRead{0u, 0u};
        void* mapped = nullptr;
        if (SUCCEEDED(lease->readback->Map(0u, &noRead, &mapped)) && mapped) {
            auto* const dst = static_cast<uint8_t*>(mapped);
            if (statsBytes > 0ull) {
                std::memset(dst, 0xFF, static_cast<size_t>(statsBytes));
            }
            if (argBytes > 0ull) {
                std::memset(dst + lease->argBaseOffset, 0, static_cast<size_t>(argBytes));
            }
            const UINT64 tailOffset = lease->indirectSnapBaseOffset;
            if (lease->totalReadbackBytes > tailOffset) {
                std::memset(
                    dst + tailOffset, 0xCC,
                    static_cast<size_t>(lease->totalReadbackBytes - tailOffset));
            }
            lease->readback->Unmap(0u, nullptr);
        }
        if (allowPipelineStats) {
            lease->metas.reserve(256u);
        }
        return lease;
    }
    catch (...) {
        return nullptr;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *out = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override
    {
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() noexcept override
    {
        const ULONG rem = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            const bool anyRecorded =
                !metas.empty() || !indirectSnaps.empty() || !csUavSnaps.empty() ||
                !bindlessPsDraws.empty() || !csInputSnaps.empty();
            if (IsProcessShuttingDown()) {
                static_cast<void>(queryHeap.Detach());
                static_cast<void>(readback.Detach());
            } else if (resolved && anyRecorded && readback) {
                const D3D12_RANGE readRange{0u, static_cast<SIZE_T>(totalReadbackBytes)};
                void* mapped = nullptr;
                if (SUCCEEDED(readback->Map(0u, &readRange, &mapped)) && mapped) {
                    const auto* base = static_cast<const uint8_t*>(mapped);
                    Aggregator::Instance().Absorb(
                        frame3d, useStats1,
                        metas.empty() ? nullptr : metas.data(), metas.size(),
                        metas.empty() ? nullptr : base, statStride,
                        metas.empty() ? nullptr : reinterpret_cast<const uint32_t*>(base + argBaseOffset),
                        indirectSnaps.empty() ? nullptr : indirectSnaps.data(), indirectSnaps.size(),
                        indirectSnaps.empty() ? nullptr : (base + indirectSnapBaseOffset), kIndirectSnapStride,
                        csUavSnaps.empty() ? nullptr : csUavSnaps.data(), csUavSnaps.size(),
                        csUavSnaps.empty() ? nullptr : (base + csUavSnapBaseOffset), kCsUavSnapStride,
                        bindlessPsDraws.empty() ? nullptr : bindlessPsDraws.data(), bindlessPsDraws.size(),
                        texReadbackCount > 0u ? (base + texReadbackBaseOffset) : nullptr,
                        kTexReadbackStride, texReadbackCount,
                        csInputSnaps.empty() ? nullptr : csInputSnaps.data(), csInputSnaps.size(),
                        csInputSnaps.empty() ? nullptr : (base + csInputSnapBaseOffset), kCsInputSnapStride);
                    const D3D12_RANGE noWrite{0u, 0u};
                    readback->Unmap(0u, &noWrite);
                    Aggregator::Instance().FlushReport(/*forceWrite=*/false);
                }
            }
            delete this;
        }
        return rem;
    }

    D3D12_QUERY_TYPE QueryType() const noexcept
    {
        return useStats1
            ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1
            : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    }

    UINT BeginDraw(
        ID3D12GraphicsCommandList* cmd,
        const DrawMeta& meta,
        ID3D12Resource* clampedArgs = nullptr,
        UINT64 clampedOffset = 0ull,
        UINT argCopyBytes = 0u,
        ID3D12Resource* clampedCount = nullptr,
        UINT64 clampedCountOffset = 0ull) noexcept
    try
    {
        if (!cmd || !queryHeap || !readback || metas.size() >= kMaxDrawsPerList) {
            return UINT_MAX;
        }
        const UINT slot = static_cast<UINT>(metas.size());
        if (meta.isIndirect && clampedArgs && argCopyBytes > 0u) {
            const UINT copyBytes = (std::min)(argCopyBytes, 20u);
            D3D12_RESOURCE_BARRIER toCopy{};
            toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toCopy.Transition.pResource = clampedArgs;
            toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
            toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            cmd->ResourceBarrier(1u, &toCopy);

            const UINT64 dstOff = argBaseOffset + static_cast<UINT64>(slot) * kArgSlotBytes;
            cmd->CopyBufferRegion(readback.Get(), dstOff, clampedArgs, clampedOffset, copyBytes);
            if (meta.hasCount && clampedCount == clampedArgs) {
                cmd->CopyBufferRegion(readback.Get(), dstOff + 20ull, clampedArgs, clampedCountOffset, 4ull);
            }

            std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
            cmd->ResourceBarrier(1u, &toCopy);
        }
        metas.push_back(meta);
        cmd->BeginQuery(queryHeap.Get(), QueryType(), slot);
        return slot;
    }
    catch (...) {
        return UINT_MAX;
    }

    void EndDraw(ID3D12GraphicsCommandList* cmd, UINT slot) noexcept
    {
        if (cmd && queryHeap && slot != UINT_MAX) {
            cmd->EndQuery(queryHeap.Get(), QueryType(), slot);
        }
    }

    bool RecordIndirectBufSnapshot(
        ID3D12GraphicsCommandList* cmd,
        IndirectBufMeta meta,
        ID3D12Resource* srcRes,
        UINT64 srcOffset,
        D3D12_RESOURCE_STATES srcState,
        ID3D12Resource* clampedArgs,
        UINT64 clampedOffset,
        UINT64 clampedWidthBytes,
        ID3D12Resource* srcCountRes = nullptr,
        UINT64 srcCountOffset = 0ull,
        D3D12_RESOURCE_STATES srcCountState = D3D12_RESOURCE_STATE_COMMON,
        bool srcCountIsUpload = false,
        ID3D12Resource* clampedCount = nullptr,
        UINT64 clampedCountOffset = 0ull) noexcept
    try
    {
        if (!cmd || !readback || indirectSnaps.size() >= kMaxIndirectSnapsPerList) {
            return false;
        }
        for (const auto& existing : indirectSnaps) {
            if (existing.primarySha64 == meta.primarySha64 &&
                existing.srcResPtr == meta.srcResPtr &&
                existing.srcOffset == meta.srcOffset) {
                return false;
            }
        }
        const UINT slot = static_cast<UINT>(indirectSnaps.size());
        const UINT64 dstOff = indirectSnapBaseOffset + static_cast<UINT64>(slot) * kIndirectSnapStride;

        if (srcRes && srcOffset < meta.srcWidthBytes) {
            const UINT preBytes = static_cast<UINT>((std::min)(meta.srcWidthBytes - srcOffset, UINT64{64}));
            if (preBytes > 0u) {
                meta.preCopyBytes = preBytes;
                if (!meta.isUpload && meta.allowUav) {
                    D3D12_RESOURCE_BARRIER uavB{};
                    uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavB.UAV.pResource = srcRes;
                    cmd->ResourceBarrier(1u, &uavB);
                }
                const bool needTrans =
                    !meta.isUpload && ((srcState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
                D3D12_RESOURCE_BARRIER b{};
                if (needTrans) {
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {srcRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    cmd->ResourceBarrier(1u, &b);
                }
                cmd->CopyBufferRegion(readback.Get(), dstOff, srcRes, srcOffset, preBytes);
                if (needTrans) {
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    cmd->ResourceBarrier(1u, &b);
                }
            }
        }

        if (clampedArgs && clampedOffset < clampedWidthBytes) {
            const UINT postBytes = static_cast<UINT>((std::min)(clampedWidthBytes - clampedOffset, UINT64{64}));
            if (postBytes > 0u) {
                meta.postCopyBytes = postBytes;
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition = {
                    clampedArgs, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
                cmd->ResourceBarrier(1u, &b);
                cmd->CopyBufferRegion(readback.Get(), dstOff + 64ull, clampedArgs, clampedOffset, postBytes);
                if (meta.hasCount && clampedCount == clampedArgs && clampedCountOffset + 4ull <= clampedWidthBytes) {
                    cmd->CopyBufferRegion(readback.Get(), dstOff + 132ull, clampedArgs, clampedCountOffset, 4ull);
                }
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                cmd->ResourceBarrier(1u, &b);
            }
        }

        if (meta.hasCount && srcCountRes) {
            const auto cntDesc = srcCountRes->GetDesc();
            if (cntDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
                srcCountOffset + 4ull <= cntDesc.Width) {
                const bool needTrans =
                    !srcCountIsUpload && ((srcCountState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
                D3D12_RESOURCE_BARRIER b{};
                if (needTrans) {
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {
                        srcCountRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        srcCountState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    cmd->ResourceBarrier(1u, &b);
                }
                cmd->CopyBufferRegion(readback.Get(), dstOff + 128ull, srcCountRes, srcCountOffset, 4ull);
                if (needTrans) {
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    cmd->ResourceBarrier(1u, &b);
                }
            }
        }

        indirectSnaps.push_back(meta);
        return true;
    }
    catch (...) {
        return false;
    }

    bool RecordTexReadbackSlot(
        ID3D12GraphicsCommandList* cmd,
        ID3D12Resource* texRes,
        DXGI_FORMAT resFmt,
        DXGI_FORMAT srvFmt,
        UINT subresource,
        UINT mipW,
        UINT mipH,
        D3D12_RESOURCE_STATES curState,
        UINT& outSlot,
        UINT& outReadBytes,
        UINT texX = 0u,
        UINT texY = 0u) noexcept
    {
        outSlot = UINT_MAX;
        outReadBytes = 0u;
        if (!cmd || !readback || !texRes || texReadbackCount >= kMaxTexReadbacksPerList) {
            return false;
        }
        bool isBc = false;
        UINT readBytes = 0u;
        const DXGI_FORMAT copyFmt = ResolveTexCopyFormat(resFmt, srvFmt, isBc, readBytes);
        if (copyFmt == DXGI_FORMAT_UNKNOWN || readBytes == 0u) {
            return false;
        }
        const UINT boxW = isBc ? 4u : 1u;
        const UINT boxH = isBc ? 4u : 1u;
        const UINT alignedX = isBc ? (texX & ~3u) : texX;
        const UINT alignedY = isBc ? (texY & ~3u) : texY;
        if (mipW < boxW || mipH < boxH ||
            alignedX > mipW - boxW || alignedY > mipH - boxH) {
            return false;
        }
        const UINT slot = texReadbackCount++;
        const UINT64 dstOff = texReadbackBaseOffset + static_cast<UINT64>(slot) * kTexReadbackStride;

        const bool needTrans = ((curState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
        D3D12_RESOURCE_BARRIER b{};
        if (needTrans) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {texRes, subresource, curState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            cmd->ResourceBarrier(1u, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = dstOff;
        dst.PlacedFootprint.Footprint.Format = copyFmt;
        dst.PlacedFootprint.Footprint.Width = boxW;
        dst.PlacedFootprint.Footprint.Height = boxH;
        dst.PlacedFootprint.Footprint.Depth = 1u;
        dst.PlacedFootprint.Footprint.RowPitch = 256u;

        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = texRes;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = subresource;

        const D3D12_BOX box{alignedX, alignedY, 0u, alignedX + boxW, alignedY + boxH, 1u};
        cmd->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, &box);
        if (needTrans) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cmd->ResourceBarrier(1u, &b);
        }
        outSlot = slot;
        outReadBytes = readBytes;
        return true;
    }

    bool RecordCsUavSnapshot(
        ID3D12GraphicsCommandList* cmd,
        CsUavMeta meta,
        ID3D12Resource* uavRes,
        D3D12_RESOURCE_STATES curState,
        bool isUpload,
        bool allowUav) noexcept
    try
    {
        if (!cmd || !readback || csUavSnaps.size() >= kMaxCsUavSnapsPerList) {
            return false;
        }
        for (const auto& existing : csUavSnaps) {
            if (existing.csSha64 == meta.csSha64 &&
                existing.resPtr == meta.resPtr &&
                existing.mipSlice == meta.mipSlice) {
                return false;
            }
        }
        const UINT slot = static_cast<UINT>(csUavSnaps.size());
        if (!meta.isTexture && uavRes && !isUpload && meta.widthBytes > 0ull) {
            const UINT copyBytes = static_cast<UINT>((std::min)(meta.widthBytes, UINT64{64}));
            if (copyBytes > 0u) {
                meta.copyBytes = copyBytes;
                if (allowUav) {
                    D3D12_RESOURCE_BARRIER uavB{};
                    uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uavB.UAV.pResource = uavRes;
                    cmd->ResourceBarrier(1u, &uavB);
                }
                const bool needTrans = ((curState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
                D3D12_RESOURCE_BARRIER b{};
                if (needTrans) {
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition = {
                        uavRes, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        curState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    cmd->ResourceBarrier(1u, &b);
                }
                const UINT64 dstOff = csUavSnapBaseOffset + static_cast<UINT64>(slot) * kCsUavSnapStride;
                cmd->CopyBufferRegion(readback.Get(), dstOff, uavRes, 0ull, copyBytes);
                if (needTrans) {
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    cmd->ResourceBarrier(1u, &b);
                }
            }
        } else if (meta.isTexture && uavRes && !isUpload) {
            const auto d = uavRes->GetDesc();
            if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                d.SampleDesc.Count == 1u &&
                (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0 &&
                meta.mipSlice < d.MipLevels) {
                const UINT mipW = static_cast<UINT>((std::max)(UINT64{1}, d.Width >> meta.mipSlice));
                const UINT mipH = (std::max)(UINT{1}, d.Height >> meta.mipSlice);
                UINT texSlot = UINT_MAX;
                UINT texBytes = 0u;
                if (RecordTexReadbackSlot(
                        cmd, uavRes, d.Format, d.Format, meta.mipSlice, mipW, mipH,
                        curState, texSlot, texBytes)) {
                    meta.hasTexReadback = true;
                    meta.texReadbackSlot = texSlot;
                    meta.texReadBytes = texBytes;
                    if (mipW > 1u || mipH > 1u) {
                        UINT centerSlot = UINT_MAX;
                        UINT centerBytes = 0u;
                        if (RecordTexReadbackSlot(
                                cmd, uavRes, d.Format, d.Format, meta.mipSlice, mipW, mipH,
                                curState, centerSlot, centerBytes, mipW / 2u, mipH / 2u)) {
                            meta.hasCenterReadback = true;
                            meta.centerReadbackSlot = centerSlot;
                        }
                    }
                }
            }
        }
        csUavSnaps.push_back(meta);
        return true;
    }
    catch (...) {
        return false;
    }

    bool HasCsInputSha(uint64_t csSha64) const noexcept
    {
        if (csInputSnaps.size() >= kMaxCsInputSnapsPerList) {
            return true;
        }
        for (const auto& existing : csInputSnaps) {
            if (existing.csSha64 == csSha64) {
                return true;
            }
        }
        return false;
    }

    bool RecordCsInputBufSnapshot(
        ID3D12GraphicsCommandList* cmd,
        CsInputMeta meta,
        ID3D12Resource* res,
        UINT64 byteOffset,
        D3D12_RESOURCE_STATES curState,
        bool isUpload,
        bool allowUav) noexcept
    try
    {
        if (!cmd || !readback || !res || csInputSnaps.size() >= kMaxCsInputSnapsPerList) {
            return false;
        }
        const auto d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || byteOffset >= d.Width) {
            return false;
        }
        const UINT copyBytes = static_cast<UINT>((std::min)(d.Width - byteOffset, UINT64{64}));
        if (copyBytes == 0u) {
            return false;
        }
        const UINT slot = static_cast<UINT>(csInputSnaps.size());
        meta.byteOffset = byteOffset;
        meta.widthBytes = d.Width;
        meta.height = 1u;
        meta.copyBytes = copyBytes;
        meta.hasCpuData = false;

        if (!isUpload && allowUav) {
            D3D12_RESOURCE_BARRIER uavB{};
            uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavB.UAV.pResource = res;
            cmd->ResourceBarrier(1u, &uavB);
        }
        const bool needTrans =
            !isUpload && ((curState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0);
        D3D12_RESOURCE_BARRIER b{};
        if (needTrans) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {
                res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                curState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            cmd->ResourceBarrier(1u, &b);
        }
        const UINT64 dstOff = csInputSnapBaseOffset + static_cast<UINT64>(slot) * kCsInputSnapStride;
        cmd->CopyBufferRegion(readback.Get(), dstOff, res, byteOffset, copyBytes);
        if (needTrans) {
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cmd->ResourceBarrier(1u, &b);
        }
        csInputSnaps.push_back(meta);
        return true;
    }
    catch (...) {
        return false;
    }

    bool RecordCsInputCpuSnapshot(
        CsInputMeta meta,
        const void* cpuBytes,
        UINT byteLen) noexcept
    try
    {
        if (!cpuBytes || byteLen == 0u || csInputSnaps.size() >= kMaxCsInputSnapsPerList) {
            return false;
        }
        const UINT copyBytes = (std::min)(byteLen, 64u);
        meta.copyBytes = copyBytes;
        meta.hasCpuData = true;
        std::memset(meta.cpuDwords, 0, sizeof(meta.cpuDwords));
        std::memcpy(meta.cpuDwords, cpuBytes, copyBytes);
        csInputSnaps.push_back(meta);
        return true;
    }
    catch (...) {
        return false;
    }

    bool RecordCsInputTexSnapshot(
        ID3D12GraphicsCommandList* cmd,
        CsInputMeta meta,
        ID3D12Resource* texRes,
        DXGI_FORMAT srvFmt,
        D3D12_RESOURCE_STATES curState) noexcept
    try
    {
        if (!cmd || !readback || !texRes || csInputSnaps.size() >= kMaxCsInputSnapsPerList) {
            return false;
        }
        const auto d = texRes->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            d.SampleDesc.Count != 1u ||
            (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 ||
            meta.mipSlice >= d.MipLevels) {
            return false;
        }
        const UINT mipW = static_cast<UINT>((std::max)(UINT64{1}, d.Width >> meta.mipSlice));
        const UINT mipH = (std::max)(UINT{1}, d.Height >> meta.mipSlice);
        meta.widthBytes = d.Width;
        meta.height = d.Height;
        meta.format = static_cast<uint16_t>(d.Format);
        meta.srvFormat = static_cast<uint16_t>(srvFmt);
        meta.mipLevels = d.MipLevels;
        UINT texSlot = UINT_MAX;
        UINT texBytes = 0u;
        if (RecordTexReadbackSlot(
                cmd, texRes, d.Format, srvFmt, meta.mipSlice, mipW, mipH,
                curState, texSlot, texBytes)) {
            meta.hasTexReadback = true;
            meta.texReadbackSlot = texSlot;
            meta.texReadBytes = texBytes;
            if (mipW > 1u || mipH > 1u) {
                UINT centerSlot = UINT_MAX;
                UINT centerBytes = 0u;
                if (RecordTexReadbackSlot(
                        cmd, texRes, d.Format, srvFmt, meta.mipSlice, mipW, mipH,
                        curState, centerSlot, centerBytes, mipW / 2u, mipH / 2u)) {
                    meta.hasCenterReadback = true;
                    meta.centerReadbackSlot = centerSlot;
                }
            }
        }
        csInputSnaps.push_back(meta);
        return true;
    }
    catch (...) {
        return false;
    }

    bool HasBindlessPsSha(uint64_t psSha64) const noexcept
    {
        if (bindlessPsDraws.size() >= kMaxBindlessPsPerList) {
            return true;
        }
        for (const auto& d : bindlessPsDraws) {
            if (d.psSha64 == psSha64) {
                return true;
            }
        }
        return false;
    }

    void PushBindlessPsDraw(BindlessPsDrawMeta&& meta) noexcept
    try
    {
        if (bindlessPsDraws.size() < kMaxBindlessPsPerList) {
            bindlessPsDraws.push_back(std::move(meta));
        }
    }
    catch (...) {
    }

    void Resolve(ID3D12GraphicsCommandList* cmd) noexcept
    {
        if (resolved || !cmd || !readback) {
            return;
        }
        const bool anyRecorded =
            !metas.empty() || !indirectSnaps.empty() || !csUavSnaps.empty() ||
            !bindlessPsDraws.empty() || !csInputSnaps.empty();
        if (!anyRecorded) {
            return;
        }
        if (queryHeap && !metas.empty()) {
            cmd->ResolveQueryData(
                queryHeap.Get(), QueryType(), 0u, static_cast<UINT>(metas.size()),
                readback.Get(), 0ull);
        }
        resolved = true;
    }
};

struct ActiveListKey {
    const void* listPtr = nullptr;
    UINT64 recordingGen = 0ull;
    bool operator==(const ActiveListKey& o) const noexcept = default;
};

struct ActiveListKeyHash {
    size_t operator()(const ActiveListKey& k) const noexcept
    {
        return (reinterpret_cast<uintptr_t>(k.listPtr) * 11400714819323198485ull) ^
               (k.recordingGen * 14029467366897019727ull);
    }
};

class ActiveLeaseMap final {
public:
    static ActiveLeaseMap& Instance() noexcept
    {
        static auto* s_inst = new ActiveLeaseMap();
        return *s_inst;
    }

    DiagLease* GetOrCreate(
        const void* listPtr, UINT64 recGen, ID3D12Device* dev, UINT frame,
        bool allowPipelineStats = true) noexcept
    try
    {
        const ActiveListKey key{listPtr, recGen};
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            return it->second.Get();
        }
        Microsoft::WRL::ComPtr<DiagLease> created;
        created.Attach(DiagLease::Create(dev, frame, allowPipelineStats));
        if (!created) {
            return nullptr;
        }
        DiagLease* raw = created.Get();
        map_.emplace(key, std::move(created));
        return raw;
    }
    catch (...) {
        return nullptr;
    }

    Microsoft::WRL::ComPtr<DiagLease> Take(const void* listPtr, UINT64 recGen) noexcept
    {
        const ActiveListKey key{listPtr, recGen};
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it == map_.end()) {
            return {};
        }
        Microsoft::WRL::ComPtr<DiagLease> out = std::move(it->second);
        map_.erase(it);
        return out;
    }

    void DetachAllOnExit() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& kv : map_) {
            static_cast<void>(kv.second.Detach());
        }
        map_.clear();
    }

private:
    std::mutex mutex_;
    std::unordered_map<ActiveListKey, Microsoft::WRL::ComPtr<DiagLease>, ActiveListKeyHash> map_;
};

struct ScopedDrawGuard {
    DiagLease* lease = nullptr;
    ID3D12GraphicsCommandList* cmd = nullptr;
    UINT slot = UINT_MAX;

    ScopedDrawGuard() noexcept = default;
    ScopedDrawGuard(const ScopedDrawGuard&) = delete;
    ScopedDrawGuard& operator=(const ScopedDrawGuard&) = delete;
    ScopedDrawGuard(ScopedDrawGuard&& o) noexcept
        : lease(o.lease), cmd(o.cmd), slot(o.slot)
    {
        o.lease = nullptr;
        o.cmd = nullptr;
        o.slot = UINT_MAX;
    }
    ScopedDrawGuard& operator=(ScopedDrawGuard&& o) noexcept
    {
        if (this != &o) {
            End();
            lease = o.lease;
            cmd = o.cmd;
            slot = o.slot;
            o.lease = nullptr;
            o.cmd = nullptr;
            o.slot = UINT_MAX;
        }
        return *this;
    }

    void End() noexcept
    {
        if (lease && cmd && slot != UINT_MAX) {
            lease->EndDraw(cmd, slot);
            slot = UINT_MAX;
        }
    }
    ~ScopedDrawGuard() noexcept { End(); }
};

inline ScopedDrawGuard BeginDrawIfTargetFrame(
    const void* listPtr,
    UINT64 recordingGen,
    ID3D12Device* device,
    ID3D12GraphicsCommandList* cmd,
    UINT cur3dFrame,
    UINT64 rtW,
    UINT rtH,
    bool hasDepth,
    UINT rtCount,
    DXGI_FORMAT rtv0Fmt,
    DXGI_FORMAT dsvFmt,
    uint8_t renderFlags,
    const uint8_t* primarySha256,
    const uint8_t* psSha256,
    DrawOpKind opKind,
    UINT directX,
    UINT directY,
    UINT directZ,
    UINT maxCount,
    bool isIndirect,
    bool hasCount,
    ID3D12Resource* clampedArgs = nullptr,
    UINT64 clampedArgPayloadOffset = 0ull,
    UINT argCopyBytes = 0u,
    ID3D12Resource* clampedCount = nullptr,
    UINT64 clampedCountOffset = 0ull) noexcept
{
    ScopedDrawGuard guard{};
    if (!IsEnabled()) [[likely]] {
        return guard;
    }
    const UINT target = Target3dFrame();
    if (cur3dFrame != target || !hasDepth || rtW < 640ull || rtH < 360u || !device || !cmd) {
        return guard;
    }
    DiagLease* lease = ActiveLeaseMap::Instance().GetOrCreate(
        listPtr, recordingGen, device, cur3dFrame, /*allowPipelineStats=*/true);
    if (!lease) {
        return guard;
    }
    DrawMeta meta{};
    if (primarySha256) {
        std::memcpy(&meta.primarySha64, primarySha256, sizeof(meta.primarySha64));
    }
    if (psSha256) {
        std::memcpy(&meta.psSha64, psSha256, sizeof(meta.psSha64));
    }
    meta.opKind = opKind;
    meta.rtCount = static_cast<uint8_t>((std::min)(rtCount, 255u));
    meta.renderFlags = renderFlags;
    meta.isIndirect = isIndirect;
    meta.hasCount = hasCount;
    meta.rtv0Fmt = static_cast<uint16_t>(rtv0Fmt);
    meta.dsvFmt = static_cast<uint16_t>(dsvFmt);
    meta.rtW = static_cast<uint32_t>((std::min)(rtW, static_cast<UINT64>(UINT32_MAX)));
    meta.rtH = static_cast<uint32_t>(rtH);
    meta.directX = directX;
    meta.directY = directY;
    meta.directZ = directZ;
    meta.maxCount = maxCount;

    const UINT slot = lease->BeginDraw(
        cmd, meta, clampedArgs, clampedArgPayloadOffset, argCopyBytes,
        clampedCount, clampedCountOffset);
    if (slot != UINT_MAX) {
        guard.lease = lease;
        guard.cmd = cmd;
        guard.slot = slot;
    }
    return guard;
}

inline void FlushReport(bool isExit) noexcept
{
    if (!IsEnabled()) {
        return;
    }
    Aggregator::Instance().FlushReport(/*forceWrite=*/isExit);
    if (isExit) {
        ActiveLeaseMap::Instance().DetachAllOnExit();
    }
}

} // namespace pc_compat::d3d12_internal::gbuffer_pipeline_diag
