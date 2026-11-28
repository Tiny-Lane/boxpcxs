#include "d3d12_xs_internal.h"
#include "../compute/rdna2_detile_cs.h"
#include "../memory/scarlett_translated_page_directory.h"
#include "../translated/translated_pipeline_library.h"

#include <filesystem>
#include <limits>
#include <shared_mutex>
#include <unordered_map>

namespace pc_compat::d3d12_internal {

namespace {

struct CommandSignatureRegistry {
    mutable std::shared_mutex mutex;
    std::unordered_map<UINT64, CommandSignatureMeta> entries;
};

CommandSignatureRegistry& GetCommandSignatureRegistry() noexcept
{
    static CommandSignatureRegistry* s_reg = new CommandSignatureRegistry();
    return *s_reg;
}

UINT IndirectArgumentByteSize(const D3D12_INDIRECT_ARGUMENT_DESC& arg) noexcept
{
    switch (static_cast<UINT>(arg.Type)) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
        return static_cast<UINT>(sizeof(D3D12_DRAW_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
        return static_cast<UINT>(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
        return static_cast<UINT>(sizeof(D3D12_VERTEX_BUFFER_VIEW));
    case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW:
        return static_cast<UINT>(sizeof(D3D12_INDEX_BUFFER_VIEW));
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        return arg.Constant.Num32BitValuesToSet * static_cast<UINT>(sizeof(UINT32));
    case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        return static_cast<UINT>(sizeof(D3D12_GPU_VIRTUAL_ADDRESS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_RAYS_DESC));
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_MESH_ARGUMENTS));
    case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
        return static_cast<UINT>(sizeof(UINT32));
    case 0x64u: // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_PADDING
        return arg.VertexBuffer.Slot; // Padding.SizeInBytes shares offset 0 of the union
    case 0x68u: // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCHX
    case 0x69u:
        return static_cast<UINT>(sizeof(D3D12_DISPATCH_ARGUMENTS));
    case 0x6Bu: // D3D12XBOX_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH_X
        return pc_compat::ScarlettIndirectClampPass::kXboxMeshXArgumentBytes;
    default:
        return 12u;
    }
}

} // namespace

void RegisterCommandSignatureMeta(
    const void* cmdSigPtr,
    const D3D12_COMMAND_SIGNATURE_DESC& desc) noexcept
{
    if (!cmdSigPtr || desc.NumArgumentDescs == 0u || !desc.pArgumentDescs) {
        return;
    }
    CommandSignatureMeta meta{};
    meta.byteStride = desc.ByteStride;
    meta.numArguments = desc.NumArgumentDescs;
    meta.hasRootArgs = false;
    UINT byteOff = 0u;
    UINT primaryType = static_cast<UINT>(desc.pArgumentDescs[desc.NumArgumentDescs - 1u].Type);
    bool foundNonPaddingPrimary = false;
    for (UINT i = 0u; i < desc.NumArgumentDescs; ++i) {
        const auto& arg = desc.pArgumentDescs[i];
        const UINT argType = static_cast<UINT>(arg.Type);
        if (argType != 0x64u) {
            primaryType = argType;
            meta.primaryArgumentByteOffset = byteOff;
            foundNonPaddingPrimary = true;
        } else if (!foundNonPaddingPrimary && i + 1u == desc.NumArgumentDescs) {
            meta.primaryArgumentByteOffset = byteOff;
        }
        switch (argType) {
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT:
        case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW:
        case D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT:
            meta.hasRootArgs = true;
            break;
        default:
            break;
        }
        if (arg.Type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && !meta.hasDrawIndexed) {
            meta.hasDrawIndexed = true;
            meta.drawIndexedByteOffset = byteOff;
        }
        byteOff += IndirectArgumentByteSize(arg);
    }
    meta.primaryArgumentType = primaryType;
    meta.isDrawInstanced = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW));
    meta.isDispatch = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH));
    meta.isDispatchMesh = (primaryType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH) ||
                           primaryType == 0x6Bu);
    meta.isXboxExtendedDispatch = (primaryType == 0x68u || primaryType == 0x69u);
    auto& reg = GetCommandSignatureRegistry();
    std::unique_lock<std::shared_mutex> lock(reg.mutex);
    if (reg.entries.size() >= 4096u) {
        reg.entries.clear();
    }
    try {
        reg.entries.insert_or_assign(static_cast<UINT64>(reinterpret_cast<UINT_PTR>(cmdSigPtr)), meta);
    } catch (...) {}
}

bool LookupCommandSignatureMeta(
    UINT64 cmdSigPtrValue,
    CommandSignatureMeta& outMeta) noexcept
{
    outMeta = {};
    if (cmdSigPtrValue == 0ull) {
        return false;
    }
    auto& reg = GetCommandSignatureRegistry();
    std::shared_lock<std::shared_mutex> lock(reg.mutex);
    const auto it = reg.entries.find(cmdSigPtrValue);
    if (it == reg.entries.end()) {
        return false;
    }
    outMeta = it->second;
    return true;
}

namespace {

uint8_t ComputeScarlettPsoRenderFlags(
    const D3D12_BLEND_DESC& blend,
    const D3D12_RASTERIZER_DESC& rasterizer,
    D3D12_DEPTH_WRITE_MASK depthWriteMask) noexcept
{
    uint8_t flags = 0u;
    if (blend.AlphaToCoverageEnable != FALSE) {
        flags |= pc_compat::kScarlettPsoFlagAlphaToCoverage;
    }
    if (blend.RenderTarget[0].BlendEnable != FALSE) {
        flags |= pc_compat::kScarlettPsoFlagRt0BlendEnable;
    }
    if (rasterizer.CullMode == D3D12_CULL_MODE_NONE) {
        flags |= pc_compat::kScarlettPsoFlagCullNone;
    } else if (rasterizer.CullMode == D3D12_CULL_MODE_FRONT) {
        flags |= pc_compat::kScarlettPsoFlagCullFront;
    }
    if (rasterizer.FrontCounterClockwise == FALSE) {
        flags |= pc_compat::kScarlettPsoFlagFrontClockwise;
    }
    if (depthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO) {
        flags |= pc_compat::kScarlettPsoFlagDepthWriteZero;
    }
    return flags;
}

uint8_t ComputeScarlettPsoRenderFlags(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    return ComputeScarlettPsoRenderFlags(
        desc.BlendState, desc.RasterizerState, desc.DepthStencilState.DepthWriteMask);
}

// Safely extracts render-state flags from the verified 0x2B0 Scarlett graphics pipeline stream:
//   0x088 tag=BLEND(8),          payload at 0x08C: D3D12_BLEND_DESC (0x148 B)
//   0x1E0 tag=RASTERIZER(10),    payload at 0x1E4: D3D12_RASTERIZER_DESC (0x2C B)
//   0x210 tag=DEPTH_STENCIL1(21) or DEPTH_STENCIL(11), payload at 0x214: DepthWriteMask
uint8_t ExtractScarlett2B0StreamRenderFlags(const D3D12_PIPELINE_STATE_STREAM_DESC& stream) noexcept
{
    constexpr SIZE_T kScarlett2B0Size = 0x2B0u;
    constexpr SIZE_T kOffBlendTag = 0x088u;
    constexpr SIZE_T kOffBlendDesc = 0x08Cu;
    constexpr SIZE_T kOffRasterizerTag = 0x1E0u;
    constexpr SIZE_T kOffRasterizerDesc = 0x1E4u;
    constexpr SIZE_T kOffDepthStencilTag = 0x210u;
    constexpr SIZE_T kOffDepthStencilDesc = 0x214u;
    static_assert(kOffBlendDesc + sizeof(D3D12_BLEND_DESC) <= kScarlett2B0Size);
    static_assert(kOffRasterizerDesc + sizeof(D3D12_RASTERIZER_DESC) <= kScarlett2B0Size);
    static_assert(kOffDepthStencilDesc + sizeof(D3D12_DEPTH_STENCIL_DESC1) <= kScarlett2B0Size);

    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes < kScarlett2B0Size) {
        return 0u;
    }
    std::array<unsigned char, kScarlett2B0Size> copy{};
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            copy.data(), stream.pPipelineStateSubobjectStream, kScarlett2B0Size)) {
        return 0u;
    }

    uint8_t flags = 0u;
    UINT tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffBlendTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
        D3D12_BLEND_DESC blend{};
        std::memcpy(&blend, copy.data() + kOffBlendDesc, sizeof(blend));
        if (blend.AlphaToCoverageEnable != FALSE) {
            flags |= pc_compat::kScarlettPsoFlagAlphaToCoverage;
        }
        if (blend.RenderTarget[0].BlendEnable != FALSE) {
            flags |= pc_compat::kScarlettPsoFlagRt0BlendEnable;
        }
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffRasterizerTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
        D3D12_RASTERIZER_DESC rasterizer{};
        std::memcpy(&rasterizer, copy.data() + kOffRasterizerDesc, sizeof(rasterizer));
        if (rasterizer.CullMode == D3D12_CULL_MODE_NONE) {
            flags |= pc_compat::kScarlettPsoFlagCullNone;
        } else if (rasterizer.CullMode == D3D12_CULL_MODE_FRONT) {
            flags |= pc_compat::kScarlettPsoFlagCullFront;
        }
        if (rasterizer.FrontCounterClockwise == FALSE) {
            flags |= pc_compat::kScarlettPsoFlagFrontClockwise;
        }
    }

    tag = UINT_MAX;
    std::memcpy(&tag, copy.data() + kOffDepthStencilTag, sizeof(tag));
    if (tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
        tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL) {
        D3D12_DEPTH_STENCIL_DESC ds{};
        std::memcpy(&ds, copy.data() + kOffDepthStencilDesc, sizeof(ds));
        if (ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ZERO) {
            flags |= pc_compat::kScarlettPsoFlagDepthWriteZero;
        }
    }
    return flags;
}

bool QueryScarlettTiledAllocation(const D3D12_RESOURCE_DESC& desc,
                                  D3D12_RESOURCE_ALLOCATION_INFO& out) noexcept
{
    if (desc.SampleDesc.Count != 1u || desc.SampleDesc.Quality != 0u) {
        return false;
    }
    const UINT encodedLayout = static_cast<UINT>(desc.Layout);
    const bool nonRtDs =
        (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                       D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) == 0u;

    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        if (desc.MipLevels != 1u) {
            return false;
        }
        const rdna2::Format fmt = rdna2::describe(desc.Format);
        if (fmt.bytes == 0u || !std::has_single_bit(fmt.bytes) || fmt.bytes > 16u || fmt.texels != 1u) {
            return false;
        }
        const UINT64 rawBytes = desc.Width * static_cast<UINT64>(desc.Height) *
            static_cast<UINT64>(desc.DepthOrArraySize) * static_cast<UINT64>(fmt.bytes);
        const bool explicit64KiB =
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_64KB_Z) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_64KB_R_X) &&
             !(encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
               encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X))) ||
            desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
        // game_scarlett_master.exe+0x3440f7 forces Layout=0x105 (4KB_S) on TEXTURE3D before querying
        // GetResourceAllocationInfo, even when Alignment=0 (>64 KiB) promotes to 64 KiB 3D tiling.
        const bool promoted3dLayout =
            desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN ||
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R)) ||
            (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
             encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X));
        const bool implicit64KiB =
            promoted3dLayout &&
            (desc.Alignment == 0u ||
             desc.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT ||
             (desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
              rawBytes > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)) &&
            nonRtDs;
        if (!explicit64KiB && !implicit64KiB) {
            return false;
        }
        // D3D12 / RDNA2 64 KiB Standard Swizzle 3D tile shapes (width x height x depth) for 1/2/4/8/16 B/elem.
        constexpr UINT kTileW[5] = {64u, 64u, 32u, 32u, 16u};
        constexpr UINT kTileH[5] = {32u, 32u, 32u, 16u, 16u};
        constexpr UINT kTileD[5] = {32u, 16u, 16u, 16u, 16u};
        const UINT idx = static_cast<UINT>(std::countr_zero(fmt.bytes));
        const UINT64 pw = rdna2::align(static_cast<size_t>(desc.Width), kTileW[idx]);
        const UINT64 ph = rdna2::align(static_cast<size_t>(desc.Height), kTileH[idx]);
        const UINT64 pd = rdna2::align(static_cast<size_t>(desc.DepthOrArraySize), kTileD[idx]);
        const UINT64 bytes = pw * ph * pd * static_cast<UINT64>(fmt.bytes);
        if (bytes == 0u || bytes % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT != 0u) {
            return false;
        }
        out = {bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
        return true;
    }

    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
        return false;
    }

    const bool explicit4KiB =
        (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z) &&
         encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R)) ||
        (encodedLayout >= (0x100u | XG_SWIZZLE_MODE_4KB_Z_X) &&
         encodedLayout <= (0x100u | XG_SWIZZLE_MODE_4KB_R_X));
    const bool implicit4KiB =
        desc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
        nonRtDs;
    if (!explicit4KiB && !implicit4KiB) {
        return false;
    }
    if (pc_compat::uma_upload_detail::IsDepthOrMultiPlaneFormat(desc.Format) ||
        desc.Width == 0ull || desc.Width > pc_compat::uma_upload_detail::kMaxTextureDimension ||
        desc.Height == 0u || desc.Height > pc_compat::uma_upload_detail::kMaxTextureDimension ||
        desc.DepthOrArraySize == 0u || desc.DepthOrArraySize > pc_compat::uma_upload_detail::kMaxTextureArrayOrDepth) {
        return false;
    }

    const rdna2::Format fmt = rdna2::describe(desc.Format);
    if (fmt.bytes == 0u || !std::has_single_bit(fmt.bytes) || fmt.bytes > 16u || fmt.texels == 0u) {
        return false;
    }

    const UINT width = static_cast<UINT>(desc.Width);
    const UINT height = desc.Height;
    const UINT slices = static_cast<UINT>(desc.DepthOrArraySize);
    const UINT maxMips = static_cast<UINT>(std::bit_width((std::max)(width, height)));
    const UINT mipLevels = desc.MipLevels ? static_cast<UINT>(desc.MipLevels) : maxMips;
    if (mipLevels == 0u || mipLevels > maxMips || mipLevels > XG_MAX_MIPS) {
        return false;
    }

    const rdna2::Pattern& pattern = rdna2::tile4KiB[static_cast<UINT>(std::countr_zero(fmt.bytes))];
    const UINT tw = pattern.width();
    const UINT th = pattern.height();
    std::array<UINT, XG_MAX_MIPS> ew{};
    std::array<UINT, XG_MAX_MIPS> eh{};
    for (UINT l = 0u; l < mipLevels; ++l) {
        const UINT mw = (std::max)(1u, width >> l);
        const UINT mh = (std::max)(1u, height >> l);
        ew[l] = (mw + fmt.texels - 1u) / fmt.texels;
        eh[l] = (mh + fmt.texels - 1u) / fmt.texels;
    }

    const auto fits4KiBTail = [&](UINT firstLevel) noexcept -> bool {
        UINT64 window = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT / 2ull;
        for (UINT l = firstLevel; l < mipLevels; ++l, window >>= 1u) {
            if (window < fmt.bytes || ew[l] > tw || eh[l] > th) {
                return false;
            }
            if (static_cast<UINT64>(pattern.encode(ew[l] - 1u, eh[l] - 1u)) * fmt.bytes >= window) {
                return false;
            }
        }
        return true;
    };

    UINT64 sliceBytes = 0ull;
    for (UINT l = 0u; l < mipLevels; ++l) {
        if (fits4KiBTail(l)) {
            sliceBytes += D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
            break;
        }
        const UINT64 mipW = rdna2::align(ew[l], pattern.pitchWidth);
        const UINT64 mipH = rdna2::align(eh[l], pattern.pitchHeight);
        sliceBytes += mipW * mipH * static_cast<UINT64>(fmt.bytes);
    }
    const UINT64 bytes = sliceBytes * static_cast<UINT64>(slices);
    if (bytes == 0ull || bytes % D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT != 0ull) {
        return false;
    }
    out = {bytes, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT};
    return true;
}

// ---------------------------------------------------------------------------
// Per-Device Lock-Free / Sharded Fast Caches (Format Support, Descriptor
// Increments, Root Signature Metadata, Shader SHA-256, Generic Compute PSO)
// ---------------------------------------------------------------------------

constexpr std::array<uint8_t, 32> kClearRootSigSha256Bytes = {
    0xe6u, 0xafu, 0xd2u, 0x6fu, 0x75u, 0x4cu, 0x97u, 0x02u,
    0xaau, 0xb8u, 0xd1u, 0x87u, 0x7cu, 0x54u, 0xa3u, 0x0du,
    0x1fu, 0x94u, 0x6cu, 0x09u, 0xb0u, 0x46u, 0x43u, 0x14u,
    0xf9u, 0x6eu, 0x7fu, 0x4au, 0x7eu, 0x7du, 0xe1u, 0xa1u,
};

constexpr std::array<uint8_t, 32> kScaleformRootSigSha256Bytes = {
    0xdfu, 0x44u, 0xdcu, 0x51u, 0x44u, 0x51u, 0x7au, 0x00u,
    0xf0u, 0x1bu, 0xe4u, 0x23u, 0x8eu, 0xc6u, 0x3fu, 0x94u,
    0x63u, 0xbfu, 0xfcu, 0x8au, 0x03u, 0x5cu, 0x2eu, 0x02u,
    0xe7u, 0x3cu, 0xa5u, 0xaeu, 0x16u, 0x5du, 0x93u, 0x55u,
};

// {5B47C9D1-82A4-4E6F-B931-6F8E2C1A4D73}
constexpr GUID kDeviceFastRootSigSentinelGuid = {
    0x5b47c9d1u, 0x82a4u, 0x4e6fu,
    {0xb9u, 0x31u, 0x6fu, 0x8eu, 0x2cu, 0x1au, 0x4du, 0x73u}};

// {C41F8E32-9D5B-4A7C-8620-3E7B1F4C9A51}
constexpr GUID kDeviceFastComputePsoSentinelGuid = {
    0xc41f8e32u, 0x9d5bu, 0x4a7cu,
    {0x86u, 0x20u, 0x3eu, 0x7bu, 0x1fu, 0x4cu, 0x9au, 0x51u}};

struct RootSigFastRecord {
    std::vector<uint8_t> bytes;
    std::array<uint8_t, 32> sha256{};
    bool isClearRootSig = false;
    bool isScaleformRootSig = false;
};

struct ShaderBytecodeKey {
    const void* ptr = nullptr;
    SIZE_T length = 0u;
    uint64_t head0 = 0ull;
    uint64_t head1 = 0ull;
    uint64_t head2 = 0ull;
    uint64_t mid0 = 0ull;
    uint64_t tail0 = 0ull;

    bool operator==(const ShaderBytecodeKey& o) const noexcept = default;
};

struct ShaderBytecodeKeyHash {
    size_t operator()(const ShaderBytecodeKey& k) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        auto mix = [&h](uint64_t v) noexcept {
            h ^= v;
            h *= 1099511628211ull;
        };
        mix(static_cast<uint64_t>(reinterpret_cast<UINT_PTR>(k.ptr)));
        mix(static_cast<uint64_t>(k.length));
        mix(k.head0);
        mix(k.head1);
        mix(k.head2);
        mix(k.mid0);
        mix(k.tail0);
        return static_cast<size_t>(h);
    }
};

struct ShaderPairKey {
    ShaderBytecodeKey vs{};
    ShaderBytecodeKey ps{};

    bool operator==(const ShaderPairKey& o) const noexcept = default;
};

struct ShaderPairKeyHash {
    size_t operator()(const ShaderPairKey& k) const noexcept
    {
        const ShaderBytecodeKeyHash kh{};
        uint64_t h = static_cast<uint64_t>(kh(k.vs));
        h ^= static_cast<uint64_t>(kh(k.ps)) + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u);
        return static_cast<size_t>(h);
    }
};

bool BuildShaderBytecodeKey(const void* ptr, SIZE_T length, ShaderBytecodeKey& outKey) noexcept
{
    constexpr SIZE_T kMaxShaderBytes = 16u * 1024u * 1024u;
    if (!ptr || length == 0u || length > kMaxShaderBytes) {
        return false;
    }
    uint8_t head[24]{};
    uint8_t mid[8]{};
    uint8_t tail[8]{};
    const SIZE_T headLen = (std::min)(length, SIZE_T{24u});
    const SIZE_T midOff = length / 2u;
    const SIZE_T midLen = (std::min)(length - midOff, SIZE_T{8u});
    const SIZE_T tailLen = (std::min)(length, SIZE_T{8u});
    const auto* base = static_cast<const uint8_t*>(ptr);
    if (!FastSehCopyCurrentProcessMemory(head, base, headLen) ||
        !FastSehCopyCurrentProcessMemory(mid, base + midOff, midLen) ||
        !FastSehCopyCurrentProcessMemory(tail, base + (length - tailLen), tailLen)) {
        return false;
    }
    outKey.ptr = ptr;
    outKey.length = length;
    std::memcpy(&outKey.head0, head + 0u, 8u);
    std::memcpy(&outKey.head1, head + 8u, 8u);
    std::memcpy(&outKey.head2, head + 16u, 8u);
    std::memcpy(&outKey.mid0, mid, 8u);
    std::memcpy(&outKey.tail0, tail, 8u);
    return true;
}

struct FormatSupportCacheSlot {
    std::atomic<uint8_t> state{0u}; // 0=empty, 1=populating, 2=ready
    bool supportedOk = false;
    D3D12_FORMAT_SUPPORT1 support1 = D3D12_FORMAT_SUPPORT1_NONE;
    D3D12_FORMAT_SUPPORT2 support2 = D3D12_FORMAT_SUPPORT2_NONE;
};

struct GenericComputePsoSlot {
    ComPtr<ID3D12PipelineState> pipeline;
    std::once_flag registerOnce;
};

struct DeviceFastState : std::enable_shared_from_this<DeviceFastState> {
    static constexpr size_t kFormatCacheSize = 256u;
    static constexpr size_t kMaxRootSigEntries = 4096u;
    static constexpr size_t kMaxShaderSha256Entries = 16384u;
    static constexpr size_t kMaxNonBinkPairEntries = 16384u;
    static constexpr size_t kMaxGenericComputeEntries = 1024u;
    static constexpr size_t kMaxTranslatedGfxTemplates = 16384u;
    static constexpr size_t kMaxSingleCpuMirrorBytes = 16u * 1024u * 1024u;
    static constexpr size_t kMaxTotalCpuMirrorBytes = 64u * 1024u * 1024u;

    struct TranslatedGfxTemplateKey {
        const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry = nullptr;
        const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
        bool isMesh = false;
        bool operator==(const TranslatedGfxTemplateKey&) const noexcept = default;
    };

    struct TranslatedGfxTemplateKeyHash {
        size_t operator()(const TranslatedGfxTemplateKey& k) const noexcept
        {
            const uintptr_t a = reinterpret_cast<uintptr_t>(k.primaryEntry);
            const uintptr_t b = reinterpret_cast<uintptr_t>(k.psEntry);
            const uintptr_t c = k.isMesh ? static_cast<uintptr_t>(0x9e3779b97f4a7c15ull) : 0u;
            return static_cast<size_t>(
                a ^ (b * 0x9e3779b97f4a7c15ull + 0x9e3779b9u + (a << 6u) + (a >> 2u)) ^ c);
        }
    };

    std::array<std::atomic<UINT>, 4u> descriptorIncrements{};
    std::array<FormatSupportCacheSlot, kFormatCacheSize> formatSupport{};
    std::array<std::atomic<uint8_t>, kFormatCacheSize> msaaSupportBits{};

    std::atomic<bool> detileWarmupTriggered{false};
    pc_compat::Rdna2DetilePsoWarmup detilePsoWarmup{};

    std::mutex cpuMirrorMutex;
    std::vector<void*> cpuMirrorAllocations;
    size_t cpuMirrorTotalBytes = 0u;

    mutable std::shared_mutex rootSigMutex;
    std::unordered_map<const void*, std::shared_ptr<const RootSigFastRecord>> rootSigCache;

    mutable std::shared_mutex shaderSha256Mutex;
    std::unordered_map<ShaderBytecodeKey, std::array<uint8_t, 32>, ShaderBytecodeKeyHash> shaderSha256Cache;

    mutable std::shared_mutex nonBinkMutex;
    std::unordered_set<ShaderPairKey, ShaderPairKeyHash> nonBinkPairCache;
    std::unordered_set<const void*> knownBinkRoots;
    std::atomic<bool> anyBinkRegistered{false};

    mutable std::shared_mutex genericComputeMutex;
    std::unordered_map<const void*, std::shared_ptr<GenericComputePsoSlot>> genericComputePsoCache;

    std::mutex translatedCompilerMutex;
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> translatedLib;
    std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> asyncPsoCompiler;
    std::shared_ptr<pc_compat::translated_gfx::LazyGraphicsPsoMaterializer> lazyGfxMaterializer =
        std::make_shared<pc_compat::translated_gfx::LazyGraphicsPsoMaterializer>();
    bool translatedCompilerInitAttempted = false;

    mutable std::shared_mutex translatedGfxTemplateMutex;
    std::unordered_map<
        TranslatedGfxTemplateKey,
        std::shared_ptr<const pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate>,
        TranslatedGfxTemplateKeyHash>
        translatedGfxTemplateCache;

    std::mutex indirectClampMutex;
    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;

    std::mutex translatedPageDirectoryMutex;
    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
        translatedPageDirectory;
    bool translatedPageDirectoryAttempted = false;

    // Tri-state cached device capability checks: 0=unqueried, 1=unsupported, 2=supported.
    std::atomic<uint8_t> depthBoundsTestSupport{0u};
    std::atomic<uint8_t> meshShaderSupport{0u};

    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
    EnsureTranslatedPageDirectory(ScarlettDevice* self) noexcept
    {
        if (!self || !self->desktop) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
        if (!translatedPageDirectoryAttempted) {
            translatedPageDirectoryAttempted = true;
            try {
                auto dir = std::make_shared<pc_compat::ScarlettTranslatedPageDirectory>();
                const HRESULT hr = dir->Initialize(
                    self->desktop.Get(),
                    self->resourceRegistry,
                    self->addressRanges);
                if (SUCCEEDED(hr)) {
                    translatedPageDirectory = std::move(dir);
                }
            } catch (...) {
                translatedPageDirectory.reset();
            }
        }
        return translatedPageDirectory;
    }

    std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory>
    GetTranslatedPageDirectory() noexcept
    {
        std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
        return translatedPageDirectory;
    }

    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedPageDirectoryResources>
    GetPopulatedTranslatedPageDirectoryResources() noexcept
    {
        auto dir = GetTranslatedPageDirectory();
        return dir ? dir->SnapshotPopulatedResources() : nullptr;
    }

    bool IsTranslatedSlotMemoryReadyForPsoGate(ScarlettDevice* self) noexcept
    {
        auto dir = EnsureTranslatedPageDirectory(self);
        return dir != nullptr && dir->CanEnableSlotMemoryPsoCreation();
    }

    bool QueryDepthBoundsTestSupportedCached(ID3D12Device* desktop) noexcept
    {
        const uint8_t state = depthBoundsTestSupport.load(std::memory_order_acquire);
        if (state != 0u) {
            return state == 2u;
        }
        if (!desktop) {
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 opt2{};
        const bool supported =
            SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &opt2, sizeof(opt2))) &&
            opt2.DepthBoundsTestSupported != FALSE;
        depthBoundsTestSupport.store(supported ? 2u : 1u, std::memory_order_release);
        return supported;
    }

    bool QueryMeshShaderSupportedCached(ID3D12Device* desktop) noexcept
    {
        const uint8_t state = meshShaderSupport.load(std::memory_order_acquire);
        if (state != 0u) {
            return state == 2u;
        }
        if (!desktop) {
            return false;
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
        const bool supported =
            SUCCEEDED(desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7))) &&
            opt7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
        meshShaderSupport.store(supported ? 2u : 1u, std::memory_order_release);
        return supported;
    }

    std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> EnsureTranslatedCompiler(
        ID3D12Device* desktop,
        std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary>* outLib = nullptr) noexcept
    {
        if (outLib) {
            outLib->reset();
        }
        if (!desktop) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(translatedCompilerMutex);
        if (!translatedCompilerInitAttempted) {
            translatedCompilerInitAttempted = true;
            try {
                std::filesystem::path cacheDir;
                wchar_t envBuf[MAX_PATH]{};
                const DWORD envLen = GetEnvironmentVariableW(
                    L"PC_COMPAT_D3D12_PSO_CACHE_DIR", envBuf, static_cast<DWORD>(std::size(envBuf)));
                if (envLen > 0u && envLen < std::size(envBuf)) {
                    cacheDir = std::filesystem::path(envBuf);
                } else {
                    const std::wstring packPath =
                        pc_compat::translated_shader_cache::detail::ResolveDefaultPackPath();
                    if (!packPath.empty()) {
                        cacheDir = std::filesystem::path(packPath).parent_path();
                    } else {
                        wchar_t modPath[MAX_PATH]{};
                        HMODULE hMod = nullptr;
                        static const int kModuleAnchor = 0;
                        if (GetModuleHandleExW(
                                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&kModuleAnchor), &hMod) &&
                            GetModuleFileNameW(hMod, modPath, MAX_PATH) > 0u) {
                            cacheDir = std::filesystem::path(modPath).parent_path().parent_path() / L"cache" / L"psolib";
                        }
                    }
                }
                if (!cacheDir.empty()) {
                    auto lib = std::make_shared<pc_compat::translated_shader_cache::TranslatedPipelineLibrary>(
                        desktop, cacheDir);
                    if (SUCCEEDED(lib->Status())) {
                        translatedLib = std::move(lib);
                        asyncPsoCompiler = std::make_shared<pc_compat::translated_shader_cache::AsyncPsoCompiler>(
                            translatedLib, 0u);
                        pc_compat::Trace("[pc_compat][translated-psolib] ready path=%ls blobBytes=%llu",
                            translatedLib->Path().c_str(),
                            static_cast<unsigned long long>(translatedLib->Telemetry().blobBytes));
                    }
                }
            } catch (...) {
                asyncPsoCompiler.reset();
                translatedLib.reset();
            }
        }
        if (outLib && translatedLib) {
            *outLib = translatedLib;
        }
        return asyncPsoCompiler;
    }

    std::shared_ptr<pc_compat::ScarlettIndirectClampPass> EnsureIndirectClampPass(ID3D12Device* desktop) noexcept
    {
        if (!desktop) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(indirectClampMutex);
        if (!indirectClampPass) {
            try {
                indirectClampPass = std::make_shared<pc_compat::ScarlettIndirectClampPass>(desktop);
            } catch (...) {
                indirectClampPass.reset();
            }
        }
        return indirectClampPass;
    }

    std::shared_ptr<const pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate>
    GetOrPrepareTranslatedGraphicsTemplate(
        ID3D12Device* desktop,
        const pc_compat::translated_shader_cache::PackCache& pack,
        const pc_compat::translated_shader_cache::PackIndexEntry& primaryEntry,
        const pc_compat::translated_shader_cache::PackIndexEntry* psEntry,
        bool isMesh) noexcept
    {
        if (!desktop) {
            return nullptr;
        }
        const TranslatedGfxTemplateKey key{&primaryEntry, psEntry, isMesh};
        {
            std::shared_lock<std::shared_mutex> lock(translatedGfxTemplateMutex);
            const auto it = translatedGfxTemplateCache.find(key);
            if (it != translatedGfxTemplateCache.end()) {
                return it->second;
            }
        }
        pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate tmpl{};
        const HRESULT hr = pack.PrepareGraphicsTemplateFromEntries(
            desktop, primaryEntry, psEntry, isMesh, tmpl);
        if (hr != S_OK || !tmpl.translatedRoot || !tmpl.basePlanTemplate ||
            tmpl.primaryDxil.empty() || (psEntry && tmpl.psDxil.empty())) {
            return nullptr;
        }
        try {
            auto candidate = std::make_shared<
                const pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate>(
                std::move(tmpl));
            std::unique_lock<std::shared_mutex> lock(translatedGfxTemplateMutex);
            if (translatedGfxTemplateCache.size() >= kMaxTranslatedGfxTemplates) {
                translatedGfxTemplateCache.clear();
            }
            const auto [it, inserted] = translatedGfxTemplateCache.try_emplace(key, std::move(candidate));
            (void)inserted;
            return it->second;
        } catch (...) {
            return nullptr;
        }
    }

    bool QueryFormatSupportCached(
        ID3D12Device* desktop,
        DXGI_FORMAT fmt,
        D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept
    {
        outSupport = {};
        if (!desktop || fmt == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        const UINT idx = static_cast<UINT>(fmt);
        if (idx >= kFormatCacheSize) {
            outSupport.Format = fmt;
            return SUCCEEDED(desktop->CheckFeatureSupport(
                D3D12_FEATURE_FORMAT_SUPPORT, &outSupport, sizeof(outSupport)));
        }
        auto& slot = formatSupport[idx];
        if (slot.state.load(std::memory_order_acquire) == 2u) {
            outSupport.Format = fmt;
            outSupport.Support1 = slot.support1;
            outSupport.Support2 = slot.support2;
            return slot.supportedOk;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT queried{};
        queried.Format = fmt;
        const bool ok = SUCCEEDED(desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT, &queried, sizeof(queried)));
        uint8_t expected = 0u;
        if (slot.state.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel)) {
            slot.supportedOk = ok;
            slot.support1 = queried.Support1;
            slot.support2 = queried.Support2;
            slot.state.store(2u, std::memory_order_release);
        }
        outSupport = queried;
        return ok;
    }

    bool QueryMsaaSampleCountCached(
        ID3D12Device* desktop,
        DXGI_FORMAT fmt,
        UINT sampleCount) noexcept
    {
        if (!desktop || fmt == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        if (sampleCount <= 1u) {
            return true;
        }
        auto queryDirect = [&](UINT count) noexcept -> bool {
            D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
            levels.Format = fmt;
            levels.SampleCount = count;
            return SUCCEEDED(desktop->CheckFeatureSupport(
                       D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))) &&
                   levels.NumQualityLevels > 0u;
        };
        const UINT idx = static_cast<UINT>(fmt);
        if (idx >= kFormatCacheSize) {
            return queryDirect(sampleCount);
        }
        constexpr uint8_t kValid = 1u << 0u;
        constexpr uint8_t k2x = 1u << 1u;
        constexpr uint8_t k4x = 1u << 2u;
        constexpr uint8_t k8x = 1u << 3u;
        constexpr uint8_t k16x = 1u << 4u;
        uint8_t bits = msaaSupportBits[idx].load(std::memory_order_acquire);
        if ((bits & kValid) == 0u) {
            uint32_t computed = kValid;
            if (queryDirect(2u)) computed |= k2x;
            if (queryDirect(4u)) computed |= k4x;
            if (queryDirect(8u)) computed |= k8x;
            if (queryDirect(16u)) computed |= k16x;
            const uint8_t packed = static_cast<uint8_t>(computed);
            msaaSupportBits[idx].store(packed, std::memory_order_release);
            bits = packed;
        }
        switch (sampleCount) {
        case 2u: return (bits & k2x) != 0u;
        case 4u: return (bits & k4x) != 0u;
        case 8u: return (bits & k8x) != 0u;
        case 16u: return (bits & k16x) != 0u;
        default: return queryDirect(sampleCount);
        }
    }

    void OnRootSignatureDestroyed(const void* rawPtr, const void* canonicalPtr) noexcept
    {
        {
            std::unique_lock<std::shared_mutex> lock(rootSigMutex);
            if (rawPtr) {
                rootSigCache.erase(rawPtr);
            }
            if (canonicalPtr && canonicalPtr != rawPtr) {
                rootSigCache.erase(canonicalPtr);
            }
        }
        {
            std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
            if (rawPtr) {
                knownBinkRoots.erase(rawPtr);
            }
            if (canonicalPtr && canonicalPtr != rawPtr) {
                knownBinkRoots.erase(canonicalPtr);
            }
        }
    }

    void OnComputeRootSignatureDestroyed(const void* rootPtr) noexcept
    {
        std::shared_ptr<GenericComputePsoSlot> removed;
        {
            std::unique_lock<std::shared_mutex> lock(genericComputeMutex);
            const auto it = genericComputePsoCache.find(rootPtr);
            if (it != genericComputePsoCache.end()) {
                removed = std::move(it->second);
                genericComputePsoCache.erase(it);
            }
        }
        removed.reset();
    }

    bool IsKnownNonBinkPair(
        const ShaderBytecodeKey& vsKey,
        const ShaderBytecodeKey& psKey,
        const void* rootPtr) const noexcept
    {
        std::shared_lock<std::shared_mutex> lock(nonBinkMutex);
        if (rootPtr && knownBinkRoots.find(rootPtr) != knownBinkRoots.end()) {
            return false;
        }
        return nonBinkPairCache.find(ShaderPairKey{vsKey, psKey}) != nonBinkPairCache.end();
    }

    bool IsKnownBinkRoot(const void* rootPtr) const noexcept
    {
        if (!rootPtr) {
            return false;
        }
        std::shared_lock<std::shared_mutex> lock(nonBinkMutex);
        return knownBinkRoots.find(rootPtr) != knownBinkRoots.end();
    }

    void MarkBinkObserved(const void* rootPtr) noexcept
    {
        anyBinkRegistered.store(true, std::memory_order_release);
        if (!rootPtr) {
            return;
        }
        try {
            std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
            knownBinkRoots.insert(rootPtr);
        } catch (...) {
        }
    }

    void RecordNonBinkPair(const ShaderBytecodeKey& vsKey, const ShaderBytecodeKey& psKey) noexcept
    {
        try {
            std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
            if (nonBinkPairCache.size() >= kMaxNonBinkPairEntries) {
                nonBinkPairCache.clear();
            }
            nonBinkPairCache.emplace(ShaderPairKey{vsKey, psKey});
        } catch (...) {
        }
    }

    void EnsureDetilePsoWarmupStarted(ID3D12Device* desktop) noexcept
    {
        if (!desktop || !pc_compat::Rdna2DetileCs::IsEnvEnabled()) {
            return;
        }
        if (detileWarmupTriggered.load(std::memory_order_acquire)) {
            return;
        }
        if (!detileWarmupTriggered.exchange(true, std::memory_order_acq_rel)) {
            (void)detilePsoWarmup.Start(desktop);
        }
    }

    void* AllocateCpuStagingMirror(size_t bytes) noexcept
    {
        if (bytes == 0u || bytes > kMaxSingleCpuMirrorBytes) {
            return nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(cpuMirrorMutex);
            if (bytes > kMaxTotalCpuMirrorBytes ||
                cpuMirrorTotalBytes > kMaxTotalCpuMirrorBytes - bytes) {
                return nullptr;
            }
        }
        void* mem = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!mem) {
            return nullptr;
        }
        try {
            std::lock_guard<std::mutex> lock(cpuMirrorMutex);
            if (cpuMirrorTotalBytes > kMaxTotalCpuMirrorBytes - bytes) {
                VirtualFree(mem, 0u, MEM_RELEASE);
                return nullptr;
            }
            cpuMirrorAllocations.push_back(mem);
            cpuMirrorTotalBytes += bytes;
            return mem;
        } catch (...) {
            VirtualFree(mem, 0u, MEM_RELEASE);
            return nullptr;
        }
    }

    void ReleaseCpuStagingMirror(void* ptr, size_t bytes) noexcept
    {
        if (!ptr) {
            return;
        }
        bool owned = false;
        {
            std::lock_guard<std::mutex> lock(cpuMirrorMutex);
            for (auto it = cpuMirrorAllocations.begin(); it != cpuMirrorAllocations.end(); ++it) {
                if (*it == ptr) {
                    cpuMirrorAllocations.erase(it);
                    cpuMirrorTotalBytes = (cpuMirrorTotalBytes >= bytes) ? (cpuMirrorTotalBytes - bytes) : 0u;
                    owned = true;
                    break;
                }
            }
        }
        if (owned) {
            VirtualFree(ptr, 0u, MEM_RELEASE);
        }
    }

    void Shutdown() noexcept
    {
        detilePsoWarmup.Shutdown();
        std::vector<std::shared_ptr<GenericComputePsoSlot>> drainedCompute;
        {
            std::unique_lock<std::shared_mutex> lock(genericComputeMutex);
            drainedCompute.reserve(genericComputePsoCache.size());
            for (auto& kv : genericComputePsoCache) {
                drainedCompute.push_back(std::move(kv.second));
            }
            genericComputePsoCache.clear();
        }
        drainedCompute.clear();
        {
            std::unique_lock<std::shared_mutex> lock(rootSigMutex);
            rootSigCache.clear();
        }
        {
            std::unique_lock<std::shared_mutex> lock(shaderSha256Mutex);
            shaderSha256Cache.clear();
        }
        {
            std::unique_lock<std::shared_mutex> lock(nonBinkMutex);
            nonBinkPairCache.clear();
            knownBinkRoots.clear();
        }
        std::vector<void*> mirrorsToFree;
        {
            std::lock_guard<std::mutex> lock(cpuMirrorMutex);
            mirrorsToFree.swap(cpuMirrorAllocations);
            cpuMirrorTotalBytes = 0u;
        }
        for (void* ptr : mirrorsToFree) {
            if (ptr) {
                VirtualFree(ptr, 0u, MEM_RELEASE);
            }
        }
        std::shared_ptr<pc_compat::translated_shader_cache::AsyncPsoCompiler> compilerToStop;
        std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> libToSave;
        {
            std::lock_guard<std::mutex> lock(translatedCompilerMutex);
            compilerToStop = std::move(asyncPsoCompiler);
            libToSave = std::move(translatedLib);
        }
        if (compilerToStop) {
            (void)compilerToStop->Shutdown();
        } else if (libToSave) {
            (void)libToSave->SaveIfDirty(true);
        }
        {
            std::unique_lock<std::shared_mutex> lock(translatedGfxTemplateMutex);
            translatedGfxTemplateCache.clear();
        }
        if (lazyGfxMaterializer) {
            lazyGfxMaterializer->ClearTemplateCache();
        }
        {
            std::lock_guard<std::mutex> lock(indirectClampMutex);
            indirectClampPass.reset();
        }
        std::shared_ptr<pc_compat::ScarlettTranslatedPageDirectory> pageDirToStop;
        {
            std::lock_guard<std::mutex> lock(translatedPageDirectoryMutex);
            pageDirToStop = std::move(translatedPageDirectory);
            translatedPageDirectoryAttempted = false;
        }
        if (pageDirToStop) {
            pageDirToStop->Shutdown();
        }
    }
};

class DeviceFastRootSigSentinel final : public IUnknown {
public:
    DeviceFastRootSigSentinel(
        std::weak_ptr<DeviceFastState> state,
        const void* rawPtr,
        const void* canonicalPtr,
        bool isComputePsoSentinel) noexcept
        : state_(std::move(state))
        , rawPtr_(rawPtr)
        , canonicalPtr_(canonicalPtr)
        , isComputePsoSentinel_(isComputePsoSentinel)
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
    {
        if (!ppvObject) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (IsEqualIID(riid, __uuidof(IUnknown))) {
            AddRef();
            *ppvObject = static_cast<IUnknown*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG remaining = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (remaining == 0u) {
            if (auto state = state_.lock()) {
                if (isComputePsoSentinel_) {
                    state->OnComputeRootSignatureDestroyed(rawPtr_);
                } else {
                    state->OnRootSignatureDestroyed(rawPtr_, canonicalPtr_);
                }
            }
            delete this;
        }
        return remaining;
    }

private:
    std::atomic<ULONG> refs_{1u};
    std::weak_ptr<DeviceFastState> state_;
    const void* rawPtr_ = nullptr;
    const void* canonicalPtr_ = nullptr;
    bool isComputePsoSentinel_ = false;
};

struct DeviceFastStateRegistry {
    std::atomic<const ScarlettDevice*> primaryDevice{nullptr};
    std::atomic<DeviceFastState*> primaryState{nullptr};
    mutable std::shared_mutex mutex;
    std::unordered_map<const ScarlettDevice*, std::shared_ptr<DeviceFastState>> states;
};

DeviceFastStateRegistry& GetDeviceFastStateRegistry() noexcept
{
    static DeviceFastStateRegistry* s_reg = new DeviceFastStateRegistry();
    return *s_reg;
}

// Caller must hold a live reference to self (true for all COM device methods).
DeviceFastState* GetOrCreateDeviceFastState(const ScarlettDevice* self) noexcept
{
    if (!self) {
        return nullptr;
    }
    auto& reg = GetDeviceFastStateRegistry();
    if (reg.primaryDevice.load(std::memory_order_acquire) == self) {
        if (DeviceFastState* fast = reg.primaryState.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    {
        std::shared_lock<std::shared_mutex> lock(reg.mutex);
        const auto it = reg.states.find(self);
        if (it != reg.states.end()) {
            return it->second.get();
        }
    }
    try {
        auto created = std::make_shared<DeviceFastState>();
        DeviceFastState* raw = created.get();
        {
            std::unique_lock<std::shared_mutex> lock(reg.mutex);
            auto [it, inserted] = reg.states.try_emplace(self, std::move(created));
            raw = it->second.get();
            if (reg.primaryDevice.load(std::memory_order_relaxed) == nullptr) {
                reg.primaryState.store(raw, std::memory_order_release);
                reg.primaryDevice.store(self, std::memory_order_release);
            }
        }
        if (raw && self->desktop) {
            raw->EnsureDetilePsoWarmupStarted(self->desktop.Get());
        }
        return raw;
    } catch (...) {
        return nullptr;
    }
}

bool SyntheticCpuStagingMirrorEnabled() noexcept
{
    static const bool s_enabled = []() noexcept {
        wchar_t buf[8]{};
        const DWORD len = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_SYNTHETIC_CPU_STAGING_MIRROR",
            buf, static_cast<DWORD>(std::size(buf)));
        return !(len == 1u && buf[0] == L'0');
    }();
    return s_enabled;
}

void DestroyDeviceFastState(const ScarlettDevice* self) noexcept
{
    if (!self) {
        return;
    }
    auto& reg = GetDeviceFastStateRegistry();
    std::shared_ptr<DeviceFastState> removed;
    {
        std::unique_lock<std::shared_mutex> lock(reg.mutex);
        if (reg.primaryDevice.load(std::memory_order_relaxed) == self) {
            reg.primaryDevice.store(nullptr, std::memory_order_release);
            reg.primaryState.store(nullptr, std::memory_order_release);
        }
        const auto it = reg.states.find(self);
        if (it != reg.states.end()) {
            removed = std::move(it->second);
            reg.states.erase(it);
        }
    }
    if (removed) {
        removed->Shutdown();
    }
}

bool GetOrComputeShaderSha256(
    DeviceFastState* state,
    const void* ptr,
    SIZE_T length,
    std::array<uint8_t, 32>& outDigest,
    ShaderBytecodeKey* outKey = nullptr) noexcept
{
    ShaderBytecodeKey key{};
    if (!BuildShaderBytecodeKey(ptr, length, key)) {
        return false;
    }
    if (outKey) {
        *outKey = key;
    }
    if (state && length > 64u) {
        std::shared_lock<std::shared_mutex> lock(state->shaderSha256Mutex);
        const auto it = state->shaderSha256Cache.find(key);
        if (it != state->shaderSha256Cache.end()) {
            outDigest = it->second;
            return true;
        }
    }
    pc_compat::ComputeSha256(ptr, length, outDigest.data());
    if (state && length > 64u) {
        try {
            std::unique_lock<std::shared_mutex> lock(state->shaderSha256Mutex);
            if (state->shaderSha256Cache.size() >= DeviceFastState::kMaxShaderSha256Entries) {
                state->shaderSha256Cache.clear();
            }
            state->shaderSha256Cache.insert_or_assign(key, outDigest);
        } catch (...) {
        }
    }
    return true;
}

void FormatSha256HexLower(const uint8_t digest[32], char (&out)[65]) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        out[i * 2u] = kHex[(digest[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[digest[i] & 0xFu];
    }
    out[64] = '\0';
}

bool TryReclaimVramOnOom(ScarlettDevice* self) noexcept
{
    if (!self || !self->vramBudget || !self->srvBacking) {
        return false;
    }
    try {
        self->vramBudget->RefreshMemoryInfo(true);
    } catch (...) {
    }
    const UINT64 liveTex = self->srvBacking->LiveUmaTextureBytes();
    self->srvBacking->TrimUmaTexturesTo(liveTex / 2ull);
    self->srvBacking->DrainRetiredResources();
    return true;
}

inline bool IsFatalDeviceFailureHr(HRESULT hr) noexcept
{
    return hr == E_OUTOFMEMORY ||
           hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

__declspec(noinline) void LogDeviceFatalFailureSlow(
    ID3D12Device* desktopDevice,
    const pc_compat::ScarlettVramBudget* vramBudget,
    const char* methodName,
    HRESULT hr,
    void* callerReturnAddr,
    bool retriedAfterOom) noexcept
{
    static std::atomic<uint32_t> s_deviceFailLines{0u};
    const uint32_t idx = s_deviceFailLines.fetch_add(1u, std::memory_order_relaxed);
    if (idx >= 32u) {
        return;
    }

    const HRESULT removedReason = desktopDevice ? desktopDevice->GetDeviceRemovedReason() : S_OK;
    const UINT_PTR callerRva = callerReturnAddr ? ResolveCallerRva(callerReturnAddr) : 0u;

    double availPhysMB = 0.0;
    double totalPhysMB = 0.0;
    double availPageMB = 0.0;
    double totalPageMB = 0.0;
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem) != 0) {
        constexpr double kMiB = 1024.0 * 1024.0;
        availPhysMB = static_cast<double>(mem.ullAvailPhys) / kMiB;
        totalPhysMB = static_cast<double>(mem.ullTotalPhys) / kMiB;
        availPageMB = static_cast<double>(mem.ullAvailPageFile) / kMiB;
        totalPageMB = static_cast<double>(mem.ullTotalPageFile) / kMiB;
    }

    double dxgiLocalMB = 0.0;
    double dxgiBudgetMB = 0.0;
    double dxgiNonLocalMB = 0.0;
    double srvTexMB = 0.0;
    double umaL1MB = 0.0;
    double stagingMB = 0.0;
    UINT64 reclaims = 0ull;
    try {
        std::shared_ptr<pc_compat::ScarlettVramBudget> primaryBudget;
        const pc_compat::ScarlettVramBudget* budgetPtr = vramBudget;
        if (!budgetPtr) {
            primaryBudget = pc_compat::ScarlettVramBudget::GetPrimaryInstance();
            budgetPtr = primaryBudget.get();
        }
        if (budgetPtr) {
            constexpr double kMiB = 1024.0 * 1024.0;
            const auto snap = budgetPtr->SnapshotStats();
            dxgiLocalMB = static_cast<double>(snap.dxgiLocalUsageBytes) / kMiB;
            dxgiBudgetMB = static_cast<double>(snap.dxgiLocalBudgetBytes) / kMiB;
            dxgiNonLocalMB = static_cast<double>(snap.dxgiNonLocalUsageBytes) / kMiB;
            srvTexMB = static_cast<double>(snap.liveSrvTexL1Bytes) / kMiB;
            umaL1MB = static_cast<double>(snap.liveUmaL1Bytes) / kMiB;
            stagingMB = static_cast<double>(snap.liveStagingL0Bytes) / kMiB;
            reclaims = snap.reclaimTriggers;
        }
    } catch (...) {
    }

    char line[768]{};
    const int n = std::snprintf(
        line, sizeof(line),
        "[pc_compat][device_fail] #%u tid=%lu method=%s hr=0x%08lX devRemoved=0x%08lX "
        "callerRva=0x%llX retried=%u dxgi=%.1f/%.1fMB nonLocal=%.1fMB srvTex=%.1fMB "
        "umaL1=%.1fMB stg=%.1fMB reclaims=%llu availPhys=%.0f/%.0fMB availPage=%.0f/%.0fMB\r\n",
        static_cast<unsigned>(idx + 1u),
        static_cast<unsigned long>(GetCurrentThreadId()),
        methodName ? methodName : "unknown",
        static_cast<DWORD>(hr),
        static_cast<DWORD>(removedReason),
        static_cast<unsigned long long>(callerRva),
        retriedAfterOom ? 1u : 0u,
        dxgiLocalMB, dxgiBudgetMB, dxgiNonLocalMB, srvTexMB, umaL1MB, stagingMB,
        static_cast<unsigned long long>(reclaims),
        availPhysMB, totalPhysMB, availPageMB, totalPageMB);
    if (n <= 0) {
        return;
    }
    const DWORD bytesToWrite = static_cast<DWORD>(
        (static_cast<size_t>(n) < sizeof(line)) ? static_cast<size_t>(n) : (sizeof(line) - 1u));
    OutputDebugStringA(line);

    wchar_t telPath[1024]{};
    const DWORD tlen = GetEnvironmentVariableW(
        L"PC_COMPAT_TELEMETRY_FILE", telPath, static_cast<DWORD>(std::size(telPath) - 24u));
    if (tlen > 0u && tlen < std::size(telPath) - 24u) {
        wchar_t failPath[1056]{};
        std::swprintf(failPath, std::size(failPath), L"%ls.device_fail.txt", telPath);
        HANDLE fh = CreateFileW(
            failPath,
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
            nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(fh, line, bytesToWrite, &written, nullptr);
            CloseHandle(fh);
        }
    }
}

inline void MaybeLogDeviceFatalFailure(
    ScarlettDevice* self,
    const char* methodName,
    HRESULT hr,
    void* callerReturnAddr,
    bool retriedAfterOom = false) noexcept
{
    if (FAILED(hr) && IsFatalDeviceFailureHr(hr)) [[unlikely]] {
        LogDeviceFatalFailureSlow(
            self ? self->desktop.Get() : nullptr,
            self ? self->vramBudget.get() : nullptr,
            methodName, hr, callerReturnAddr, retriedAfterOom);
    }
}

template<typename CreateFn>
HRESULT CreateWithOomRetry(
    ScarlettDevice* self,
    const char* methodName,
    void* callerReturnAddr,
    CreateFn&& createFn,
    bool logOnFatal = true)
{
    HRESULT hr = createFn();
    bool retried = false;
    if (hr == E_OUTOFMEMORY && TryReclaimVramOnOom(self)) [[unlikely]] {
        retried = true;
        hr = createFn();
    }
    if (logOnFatal) {
        MaybeLogDeviceFatalFailure(self, methodName, hr, callerReturnAddr, retried);
    }
    return hr;
}

} // namespace

namespace {

constexpr UINT kScarlettFenceFlagDstorageDebugUseAfterFree = 0x80u;
constexpr UINT kScarlettDescriptorHeapTypeSamplerUnbounded = 4u;
constexpr UINT kScarlettCommandListTypeDma = 16u;
constexpr UINT kScarlettCommandQueueFlagPriorityMask = 0x0F000000u;
constexpr UINT kScarlettPipelineStateFlagToolDebug = 0x80000000u;
constexpr UINT kScarlettPipelineStateXboxOnlyFlagsMask =
    0x00008000u | // D3D12XBOX_PIPELINE_STATE_FLAG_DISABLE_RB_PLUS
    0x00100000u | // D3D12XBOX_PIPELINE_STATE_FLAG_VS_NGG
    0x00200000u | // D3D12XBOX_PIPELINE_STATE_FLAG_DISABLE_AUTO_DPBB
    0x00400000u;  // D3D12XBOX_PIPELINE_STATE_FLAG_DELETE_UNUSED_PARAMS
constexpr UINT kScarlettBufferSrvFlagStridedTyped = 0x2u;
constexpr UINT kScarlettBufferUavFlagStridedTyped = 0x2u;

constexpr D3D12_DESCRIPTOR_HEAP_TYPE TranslateScarlettDescriptorHeapType(
    D3D12_DESCRIPTOR_HEAP_TYPE type) noexcept
{
    return (static_cast<UINT>(type) == kScarlettDescriptorHeapTypeSamplerUnbounded)
        ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
        : type;
}

constexpr D3D12_COMMAND_LIST_TYPE TranslateScarlettCommandListType(
    D3D12_COMMAND_LIST_TYPE type) noexcept
{
    return (static_cast<UINT>(type) == kScarlettCommandListTypeDma)
        ? D3D12_COMMAND_LIST_TYPE_COPY
        : type;
}

constexpr D3D12_COMMAND_QUEUE_FLAGS SanitizeScarlettCommandQueueFlags(
    D3D12_COMMAND_QUEUE_FLAGS flags) noexcept
{
    return static_cast<D3D12_COMMAND_QUEUE_FLAGS>(
        static_cast<UINT>(flags) & ~kScarlettCommandQueueFlagPriorityMask);
}

constexpr D3D12_PIPELINE_STATE_FLAGS TranslateScarlettPipelineStateFlags(
    D3D12_PIPELINE_STATE_FLAGS flags) noexcept
{
    const UINT raw = static_cast<UINT>(flags);
    UINT desktop = raw & ~(kScarlettPipelineStateFlagToolDebug | kScarlettPipelineStateXboxOnlyFlagsMask);
    if ((raw & kScarlettPipelineStateFlagToolDebug) != 0u) {
        desktop |= static_cast<UINT>(D3D12_PIPELINE_STATE_FLAG_TOOL_DEBUG);
    }
    return static_cast<D3D12_PIPELINE_STATE_FLAGS>(desktop);
}

constexpr D3D12_QUERY_HEAP_TYPE TranslateScarlettQueryHeapType(
    D3D12_QUERY_HEAP_TYPE type) noexcept
{
    switch (static_cast<UINT>(type)) {
    case 7u:  // D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP
    case 10u: // D3D12XBOX_QUERY_HEAP_TYPE_TIMESTAMP_NO_SYNC
    case 11u: // D3D12XBOX_QUERY_HEAP_TYPE_DMA_TIMESTAMP_NO_SYNC
        return D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    case 9u:  // D3D12XBOX_QUERY_HEAP_TYPE_OCCLUSION_NO_SYNC
        return D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    default:
        return type;
    }
}

} // namespace

void RegisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept;
void UnregisterPrimaryDesktopDeviceForCrashForensics(ID3D12Device* device) noexcept;

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateFenceX(ScarlettDevice* self, UINT64 initial, D3D12_FENCE_FLAGS flags,
                                                       REFIID iid, void** out)
{
    // The Scarlett caller at +0x4FB0AEC unconditionally calls slot 0x60.
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (initial == pc_compat::ScarlettFence::kRemoved) {
        return E_INVALIDARG;
    }
    const D3D12_FENCE_FLAGS desktopFlags = static_cast<D3D12_FENCE_FLAGS>(
        static_cast<UINT>(flags) & ~kScarlettFenceFlagDstorageDebugUseAfterFree);
    ComPtr<ID3D12Fence> native;
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateFenceX", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateFence(initial, desktopFlags, IID_PPV_ARGS(native.GetAddressOf()));
        });
    return FAILED(hr) ? hr : pc_compat::ScarlettFence::Wrap(native.Get(), iid, out);
}

UINT STDMETHODCALLTYPE ScarlettDevice::GetDescriptorIncrementX(ScarlettDevice* self, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    const D3D12_DESCRIPTOR_HEAP_TYPE desktopType = TranslateScarlettDescriptorHeapType(type);
    const UINT typeIndex = static_cast<UINT>(desktopType);
    if (typeIndex < 4u && self && self->desktop) {
        if (DeviceFastState* fast = GetOrCreateDeviceFastState(self)) {
            const UINT cached = fast->descriptorIncrements[typeIndex].load(std::memory_order_relaxed);
            if (cached != 0u) {
                return cached;
            }
            const UINT queried = self->desktop->GetDescriptorHandleIncrementSize(desktopType);
            if (queried != 0u) {
                fast->descriptorIncrements[typeIndex].store(queried, std::memory_order_relaxed);
            }
            return queried;
        }
    }
    bool invalid = false;
    const UINT increment = pc_compat::GetDesktopDescriptorHandleIncrementSizeSafe(self ? self->desktop.Get() : nullptr,
                                                                                  desktopType,
                                                                                  &invalid);
    if (invalid && self && self->diagnosticPsoTrace) {
        self->diagnosticPsoTrace->RecordInvalidDescriptorHeapType(type);
    }
    return increment;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::QueryInterface(void* device, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (IsEqualIID(iid, pc_compat::kScarlettNativeDeviceUnwrapIid)) {
        const auto self = static_cast<ScarlettDevice*>(device);
        if (!self || !self->desktop) {
            return E_FAIL;
        }
        *out = self->desktop.Get();
        self->desktop->AddRef();
        return S_OK;
    }
    if (!IsEqualIID(iid, __uuidof(IUnknown)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Object)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device1)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device2)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device3)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device4)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device5)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device6)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device7)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device8)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device9)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device10)) &&
        !IsEqualIID(iid, __uuidof(ID3D12Device11))) {
        return E_NOINTERFACE;
    }
    AddRef(device);
    *out = device;
    return S_OK;
}

ULONG STDMETHODCALLTYPE ScarlettDevice::AddRef(void* device)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    return self->refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
}

ULONG STDMETHODCALLTYPE ScarlettDevice::Release(void* device)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    const ULONG remaining = self->refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
    if (remaining == 0u) {
        UnregisterPrimaryDesktopDeviceForCrashForensics(self->desktop.Get());
        pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().ClearForDevice(self->desktop.Get());
        DestroyDeviceFastState(self);
        if (self->vramBudget) {
            self->vramBudget->RegisterReclaimCallback(nullptr, nullptr);
        }
        if (self->srvBacking) {
            self->srvBacking->SetTextureBytesChangedCallback(nullptr, nullptr);
            self->srvBacking->SetTextureEvictionCallback(nullptr, nullptr);
        }
        if (self->descriptors) {
            self->descriptors->SetCbvRestageCallback(nullptr, nullptr);
            self->descriptors->SetDeferredUmaTexMaterializeCallback(nullptr, nullptr);
            self->descriptors->SetPendingRawMaterializeCallback(nullptr, nullptr);
        }
        if (self->descriptorReverseMap) {
            self->descriptorReverseMap->SetPendingRawResolveCallback(nullptr, nullptr);
            self->descriptorReverseMap->Clear();
        }
        if (self->activePassShared) {
            self->activePassShared->Clear();
        }
        if (self->computeRegistry) {
            self->computeRegistry->Clear();
        }
        if (self->rootSignatureCatalog) {
            self->rootSignatureCatalog->Clear();
        }
        delete self;
    }
    return remaining;
}

namespace {

void SanitizeScarlettResourceDescBase(D3D12_RESOURCE_DESC& desktopDesc) noexcept
{
    desktopDesc.Format = TranslateScarlettFormatToDesktop(desktopDesc.Format, ScarlettFormatUse::Resource);
    constexpr UINT supportedFlags =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE);
    const D3D12_RESOURCE_FLAGS translatedFlags =
        pc_compat::TranslateScarlettResourceFlagsToDesktop(desktopDesc.Flags, desktopDesc.Dimension);
    desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(static_cast<UINT>(translatedFlags) & supportedFlags);
    // Desktop D3D12 forbids depth-stencil on TEXTURE3D and DENY_SHADER_RESOURCE without depth-stencil.
    if (desktopDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                  D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
    }
    // Desktop D3D12 forbids UAV access on depth-stencil allocations.
    if (desktopDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    } else {
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            desktopDesc.Flags & ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    }
    if (desktopDesc.Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        desktopDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
}

D3D12_RESOURCE_ALLOCATION_INFO ComputeSingleScarlettAllocationInfo(
    ScarlettDevice* self,
    UINT visibleMask,
    const D3D12_RESOURCE_DESC& requestedDesc) noexcept
{
    // Streamed archive reads use this size before creating a desktop resource.
    D3D12_RESOURCE_ALLOCATION_INFO tiledAllocation{};
    const bool hasTiledAllocation = QueryScarlettTiledAllocation(requestedDesc, tiledAllocation);

    auto desktopDesc = requestedDesc;
    SanitizeScarlettResourceDescBase(desktopDesc);
    const auto originalFlags = desktopDesc.Flags;
    if (desktopDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
        (originalFlags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) {
        UINT flags = static_cast<UINT>(desktopDesc.Flags);
        DeviceFastState* fastState = GetOrCreateDeviceFastState(self);
        const auto querySupport = [&](DXGI_FORMAT fmt, D3D12_FEATURE_DATA_FORMAT_SUPPORT& outSupport) noexcept {
            if (fmt == DXGI_FORMAT_UNKNOWN) return false;
            if (fastState) {
                return fastState->QueryFormatSupportCached(self->desktop.Get(), fmt, outSupport);
            }
            outSupport = {};
            outSupport.Format = fmt;
            return SUCCEEDED(self->desktop->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &outSupport, sizeof(outSupport)));
        };
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT dsSupport{};
            const DXGI_FORMAT dsFormat = ResolveMockQueryFormat(desktopDesc.Format, true, false);
            if (!querySupport(dsFormat, dsSupport) || !(dsSupport.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
            }
        }
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT rtSupport{};
            const DXGI_FORMAT rtFormat = ResolveMockQueryFormat(desktopDesc.Format, false, false);
            if (!querySupport(rtFormat, rtSupport) || !(rtSupport.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            }
        }
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
            const DXGI_FORMAT uavFormat = ResolveMockQueryFormat(desktopDesc.Format, false, true);
            if (!querySupport(uavFormat, uavSupport) ||
                !(uavSupport.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) ||
                !(uavSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
                flags &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            }
        }
        desktopDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    }
    D3D12_RESOURCE_ALLOCATION_INFO result =
        self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.Alignment != 0) {
        desktopDesc.Alignment = 0;
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.SampleDesc.Count > 1u) {
        desktopDesc.SampleDesc = {1u, 0u};
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (result.SizeInBytes == UINT64_MAX && desktopDesc.Flags != D3D12_RESOURCE_FLAG_NONE) {
        desktopDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        result = self->desktop->GetResourceAllocationInfo(visibleMask, 1, &desktopDesc);
    }
    if (hasTiledAllocation && result.SizeInBytes != UINT64_MAX) {
        if (requestedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            requestedDesc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
            // Streamed 4 KiB tiled 2D textures must match Scarlett RDNA2 exact page counts
            // (e.g. 128x128 BC1 mips=8 = 0x3000 vs desktop 0x4000) so RDS5 chunk reads never overrun.
            if (result.SizeInBytes != tiledAllocation.SizeInBytes ||
                result.Alignment != tiledAllocation.Alignment) {
                static std::atomic<UINT> s_tiledAllocTraceCount{0u};
                const UINT traceIndex = s_tiledAllocTraceCount.fetch_add(1u, std::memory_order_relaxed);
                if (traceIndex < 64u) {
                    pc_compat::Trace("[pc_compat] Scarlett tiled allocation #%u width=%llu height=%u depth=%u mips=%u "
                                     "format=%u layout=0x%X req_align=%llu desktop=(%llu,%llu) -> (%llu,%llu)",
                                     traceIndex + 1u,
                                     static_cast<unsigned long long>(requestedDesc.Width),
                                     requestedDesc.Height,
                                     static_cast<UINT>(requestedDesc.DepthOrArraySize),
                                     static_cast<UINT>(requestedDesc.MipLevels),
                                     static_cast<UINT>(requestedDesc.Format),
                                     static_cast<UINT>(requestedDesc.Layout),
                                     static_cast<unsigned long long>(requestedDesc.Alignment),
                                     static_cast<unsigned long long>(result.SizeInBytes),
                                     static_cast<unsigned long long>(result.Alignment),
                                     static_cast<unsigned long long>(tiledAllocation.SizeInBytes),
                                     static_cast<unsigned long long>(tiledAllocation.Alignment));
                }
                result.Alignment = tiledAllocation.Alignment;
                result.SizeInBytes = tiledAllocation.SizeInBytes;
            }
        } else {
            const UINT64 effectiveAlignment = (std::max)(result.Alignment, tiledAllocation.Alignment);
            const UINT64 minBytes = effectiveAlignment
                ? ((tiledAllocation.SizeInBytes + effectiveAlignment - 1ull) & ~(effectiveAlignment - 1ull))
                : tiledAllocation.SizeInBytes;
            if (result.SizeInBytes < minBytes || result.Alignment < effectiveAlignment) {
                static std::atomic<UINT> s_tiledAlloc3dTraceCount{0u};
                const UINT traceIndex = s_tiledAlloc3dTraceCount.fetch_add(1u, std::memory_order_relaxed);
                if (traceIndex < 64u || requestedDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
                    pc_compat::Trace("[pc_compat] Scarlett tiled allocation #%u width=%llu height=%u depth=%u mips=%u "
                                     "format=%u layout=0x%X req_align=%llu desktop=(%llu,%llu) -> (%llu,%llu)",
                                     traceIndex + 1u,
                                     static_cast<unsigned long long>(requestedDesc.Width),
                                     requestedDesc.Height,
                                     static_cast<UINT>(requestedDesc.DepthOrArraySize),
                                     static_cast<UINT>(requestedDesc.MipLevels),
                                     static_cast<UINT>(requestedDesc.Format),
                                     static_cast<UINT>(requestedDesc.Layout),
                                     static_cast<unsigned long long>(requestedDesc.Alignment),
                                     static_cast<unsigned long long>(result.SizeInBytes),
                                     static_cast<unsigned long long>(result.Alignment),
                                     static_cast<unsigned long long>((std::max)(result.SizeInBytes, minBytes)),
                                     static_cast<unsigned long long>(effectiveAlignment));
                }
                result.Alignment = effectiveAlignment;
                result.SizeInBytes = (std::max)(result.SizeInBytes, minBytes);
            }
        }
    }
    if (desktopDesc.Flags != originalFlags) {
        static std::atomic<uint64_t> s_allocFlagStripTrace{0};
        if (pc_compat::ShouldSampleHotTrace(s_allocFlagStripTrace)) {
            pc_compat::Trace("[pc_compat] Scarlett mock allocation flags adjusted fmt=%u orig=%08X -> %08X bytes=%llu",
                             static_cast<UINT>(desktopDesc.Format), static_cast<UINT>(originalFlags),
                             static_cast<UINT>(desktopDesc.Flags), static_cast<unsigned long long>(result.SizeInBytes));
        }
    }
    if (result.SizeInBytes == UINT64_MAX) {
        pc_compat::Trace("[pc_compat] Scarlett allocation query unsupported dimension=%u width=%llu height=%u format=%u layout=%u flags=%08X",
            static_cast<UINT>(requestedDesc.Dimension), static_cast<unsigned long long>(requestedDesc.Width),
            requestedDesc.Height, static_cast<UINT>(requestedDesc.Format), static_cast<UINT>(requestedDesc.Layout),
            static_cast<UINT>(requestedDesc.Flags));
    }
    return result;
}

} // namespace

D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE ScarlettDevice::GetResourceAllocationInfo(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const D3D12_RESOURCE_DESC* descs)
{
    if (!out) {
        return nullptr;
    }
    const auto self = static_cast<ScarlettDevice*>(device);
    if (!self || !self->desktop) {
        *out = {UINT64_MAX, 0ull};
        return out;
    }
    if (!ScarlettGraphicsMockEnabled() || count == 0u || !descs) {
        *out = self->desktop->GetResourceAllocationInfo(visibleMask, count, descs);
        return out;
    }
    if (count == 1u) {
        *out = ComputeSingleScarlettAllocationInfo(self, visibleMask, descs[0]);
        return out;
    }
    UINT64 totalSize = 0ull;
    UINT64 maxAlign = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    for (UINT i = 0u; i < count; ++i) {
        const D3D12_RESOURCE_ALLOCATION_INFO one =
            ComputeSingleScarlettAllocationInfo(self, visibleMask, descs[i]);
        if (one.SizeInBytes == UINT64_MAX) {
            *out = {UINT64_MAX, 0ull};
            return out;
        }
        const UINT64 elemAlign =
            (one.Alignment != 0ull) ? one.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 rem = totalSize % elemAlign;
        const UINT64 pad = (rem == 0ull) ? 0ull : (elemAlign - rem);
        if (totalSize > UINT64_MAX - pad || one.SizeInBytes > UINT64_MAX - (totalSize + pad)) {
            *out = {UINT64_MAX, 0ull};
            return out;
        }
        const UINT64 offset = totalSize + pad;
        totalSize = offset + one.SizeInBytes;
        maxAlign = (std::max)(maxAlign, elemAlign);
    }
    *out = {totalSize, maxAlign};
    return out;
}

D3D12_HEAP_PROPERTIES* STDMETHODCALLTYPE ScarlettDevice::GetCustomHeapProperties(
    D3D12_HEAP_PROPERTIES* out, void* device, UINT nodeMask, D3D12_HEAP_TYPE type)
{
    const auto self = static_cast<ScarlettDevice*>(device);
    *out = self->desktop->GetCustomHeapProperties(nodeMask, type);
    static std::atomic<uint64_t> s_customHeapTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_customHeapTrace)) {
        pc_compat::Trace("[pc_compat] Scarlett GetCustomHeapProperties mask=%u type=%u -> page=%u pool=%u",
                         nodeMask, static_cast<UINT>(type), static_cast<UINT>(out->CPUPageProperty),
                         static_cast<UINT>(out->MemoryPoolPreference));
    }
    return out;
}

D3D12_RESOURCE_ALLOCATION_INFO* STDMETHODCALLTYPE ScarlettDevice::GetResourceAllocationInfoX(
    D3D12_RESOURCE_ALLOCATION_INFO* out, void* device, UINT visibleMask,
    UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* details)
{
    // Slot 0x360 is ID3D12Device8::GetResourceAllocationInfo2, which takes
    // D3D12_RESOURCE_DESC1 elements (64 bytes) rather than D3D12_RESOURCE_DESC (56 bytes).
    static_assert(sizeof(D3D12_RESOURCE_DESC) == 56u);
    static_assert(sizeof(D3D12_RESOURCE_DESC1) == 64u);
    if (!out) {
        return nullptr;
    }
    const auto self = static_cast<ScarlettDevice*>(device);
    if (!self || !self->desktop) {
        *out = {UINT64_MAX, 0ull};
        return out;
    }
    const auto* descs1 = reinterpret_cast<const D3D12_RESOURCE_DESC1*>(descs);
    if (!ScarlettGraphicsMockEnabled()) {
        ComPtr<ID3D12Device8> desktop8;
        if (SUCCEEDED(self->desktop.As(&desktop8))) {
            *out = desktop8->GetResourceAllocationInfo2(visibleMask, count, descs1, details);
            return out;
        }
        ComPtr<ID3D12Device4> desktop4;
        if (count <= 1u && SUCCEEDED(self->desktop.As(&desktop4))) {
            *out = desktop4->GetResourceAllocationInfo1(visibleMask, count, descs, details);
            return out;
        }
        *out = {UINT64_MAX, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
        return out;
    }
    if (count == 0u) {
        *out = self->desktop->GetResourceAllocationInfo(visibleMask, 0u, nullptr);
        return out;
    }
    if (!descs1) {
        if (details) {
            for (UINT i = 0u; i < count; ++i) {
                details[i] = {UINT64_MAX, 0ull, UINT64_MAX};
            }
        }
        *out = {UINT64_MAX, 0ull};
        return out;
    }
    if (count == 1u) {
        D3D12_RESOURCE_DESC baseDesc{};
        std::memcpy(&baseDesc, &descs1[0], sizeof(baseDesc));
        *out = ComputeSingleScarlettAllocationInfo(self, visibleMask, baseDesc);
        if (details) {
            *details = (out->SizeInBytes == UINT64_MAX)
                ? D3D12_RESOURCE_ALLOCATION_INFO1{UINT64_MAX, 0ull, UINT64_MAX}
                : D3D12_RESOURCE_ALLOCATION_INFO1{0ull, out->Alignment, out->SizeInBytes};
        }
        return out;
    }
    UINT64 totalSize = 0ull;
    UINT64 maxAlign = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    for (UINT i = 0u; i < count; ++i) {
        D3D12_RESOURCE_DESC baseDesc{};
        std::memcpy(&baseDesc, &descs1[i], sizeof(baseDesc));
        const D3D12_RESOURCE_ALLOCATION_INFO one =
            ComputeSingleScarlettAllocationInfo(self, visibleMask, baseDesc);
        if (one.SizeInBytes == UINT64_MAX) {
            if (details) {
                for (UINT j = i; j < count; ++j) {
                    details[j] = {UINT64_MAX, 0ull, UINT64_MAX};
                }
            }
            *out = {UINT64_MAX, 0ull};
            return out;
        }
        const UINT64 elemAlign =
            (one.Alignment != 0ull) ? one.Alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const UINT64 rem = totalSize % elemAlign;
        const UINT64 pad = (rem == 0ull) ? 0ull : (elemAlign - rem);
        if (totalSize > UINT64_MAX - pad || one.SizeInBytes > UINT64_MAX - (totalSize + pad)) {
            if (details) {
                for (UINT j = i; j < count; ++j) {
                    details[j] = {UINT64_MAX, 0ull, UINT64_MAX};
                }
            }
            *out = {UINT64_MAX, 0ull};
            return out;
        }
        const UINT64 offset = totalSize + pad;
        if (details) {
            details[i] = {offset, elemAlign, one.SizeInBytes};
        }
        totalSize = offset + one.SizeInBytes;
        maxAlign = (std::max)(maxAlign, elemAlign);
    }
    *out = {totalSize, maxAlign};
    return out;
}

LUID STDMETHODCALLTYPE ScarlettDevice::GetAdapterLuid(ScarlettDevice* self) noexcept
{
    static_assert(sizeof(LUID) == 8u);
    if (!self || !self->desktop) {
        return LUID{0u, 0};
    }
    return self->desktop->GetAdapterLuid();
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandQueue(
    ScarlettDevice* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    D3D12_COMMAND_QUEUE_DESC nativeDesc = *desc;
    nativeDesc.Type = TranslateScarlettCommandListType(desc->Type);
    nativeDesc.Flags = SanitizeScarlettCommandQueueFlags(desc->Flags);
    RegisterPrimaryDesktopDeviceForCrashForensics(self->desktop.Get());
    ComPtr<ID3D12CommandQueue> native;
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateCommandQueue", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateCommandQueue(&nativeDesc, IID_PPV_ARGS(native.GetAddressOf()));
        });
    if (FAILED(hr)) {
        return hr;
    }
    if (native) {
        const wchar_t* typeTag = (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) ? L"Direct" :
                                 (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? L"Compute" :
                                 (nativeDesc.Type == D3D12_COMMAND_LIST_TYPE_COPY) ? L"Copy" : L"Other";
        wchar_t qName[96]{};
        std::swprintf(qName, std::size(qName), L"ScarlettQueue_%ls_%p", typeTag, static_cast<void*>(native.Get()));
        static_cast<void>(native->SetName(qName));
    }
    auto* queue = new (std::nothrow) ScarlettCommandQueue{
        GetScarlettCommandQueueVTable(), 0u, 1u, nativeDesc.Type, std::move(native), self->activePassShared};
    if (!queue) {
        return E_OUTOFMEMORY;
    }
    const HRESULT query = ScarlettCommandQueue::QueryInterface(queue, iid, out);
    ScarlettCommandQueue::Release(queue);
    return query;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandQueueX(
    void* device, const ScarlettCommandQueueDesc* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }

    // Xbox selects a physical engine and queue. On Windows each request
    // creates its own queue and WDDM schedules it on the adapter.
    D3D12_COMMAND_QUEUE_DESC native{};
    native.Type = TranslateScarlettCommandListType(desc->type);
    native.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(
        static_cast<UINT>(SanitizeScarlettCommandQueueFlags(desc->flags)) &
        static_cast<UINT>(D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT));
    native.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    const auto self = static_cast<ScarlettDevice*>(device);
    const HRESULT hr = CreateCommandQueue(self, &native, iid, out);
    pc_compat::Trace("[pc_compat] Scarlett CreateCommandQueueX type=%u flags=0x%X pipe=%u queue=%u -> 0x%08lX",
                     static_cast<UINT>(desc->type), static_cast<UINT>(desc->flags),
                     desc->engineOrPipeIndex, desc->queueIndex, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateDescriptorHeap(
    ScarlettDevice* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    D3D12_DESCRIPTOR_HEAP_DESC nativeDesc = *desc;
    nativeDesc.Type = TranslateScarlettDescriptorHeapType(desc->Type);
    D3D12_DESCRIPTOR_HEAP_DESC bridgeDesc = *desc;
    bridgeDesc.Type = nativeDesc.Type;
    SIZE_T mockCpuStart = 0;
    const UINT cachedIncrement = GetDescriptorIncrementX(self, nativeDesc.Type);
    if (ScarlettGraphicsMockEnabled() &&
        (nativeDesc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
        (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
         nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
        nativeDesc.NumDescriptors > 0u &&
        cachedIncrement > 0u) {
        if (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            nativeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2) {
            nativeDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        } else if (nativeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
                   nativeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
            nativeDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        }
        // Xbox placed shader-visible descriptor heaps can pass {address, byteSize} after desc.
        const UINT64 expectedBytes64 =
            static_cast<UINT64>(desc->NumDescriptors) * static_cast<UINT64>(cachedIncrement);
        SIZE_T range[2]{};
        SIZE_T bytesRead = 0u;
        MEMORY_BASIC_INFORMATION backing{};
        if (expectedBytes64 > 0ull &&
            expectedBytes64 <= static_cast<UINT64>((std::numeric_limits<SIZE_T>::max)()) &&
            ReadProcessMemory(GetCurrentProcess(), desc + 1, range, sizeof(range), &bytesRead) &&
            bytesRead == sizeof(range) &&
            range[0] >= 0x10000u &&
            (range[0] & 0x3Fu) == 0u &&
            range[1] == static_cast<SIZE_T>(expectedBytes64) &&
            range[0] <= (std::numeric_limits<SIZE_T>::max)() - range[1]) {
            // Placed physical descriptor heaps can span multiple contiguous VirtualQuery segments
            // (e.g. 10 MiB + 1 MiB + 27 MiB). Walk adjacent committed RW segments up to range[1].
            SIZE_T cursor = range[0];
            const SIZE_T endAddr = range[0] + range[1];
            bool allCommittedRw = true;
            while (cursor < endAddr) {
                if (VirtualQuery(reinterpret_cast<const void*>(cursor), &backing, sizeof(backing)) != sizeof(backing) ||
                    backing.State != MEM_COMMIT ||
                    (backing.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0u ||
                    (backing.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
                    backing.RegionSize == 0u) {
                    allCommittedRw = false;
                    break;
                }
                const SIZE_T baseAddr = reinterpret_cast<SIZE_T>(backing.BaseAddress);
                if (baseAddr > cursor || backing.RegionSize <= (cursor - baseAddr)) {
                    allCommittedRw = false;
                    break;
                }
                const SIZE_T nextCursor = baseAddr + backing.RegionSize;
                if (nextCursor <= cursor) {
                    allCommittedRw = false;
                    break;
                }
                cursor = nextCursor;
            }
            if (allCommittedRw) {
                mockCpuStart = range[0];
            }
        }
    }

    if (self->descriptors) {
        pc_compat::ScarlettDescriptorBridge::HeapOptions options{};
        DeviceFastState* fast = GetOrCreateDeviceFastState(self);
        if (fast && self->desktop) {
            fast->EnsureDetilePsoWarmupStarted(self->desktop.Get());
        }
        void* syntheticCpuMirror = nullptr;
        size_t syntheticCpuMirrorBytes = 0u;
        if (mockCpuStart) {
            options.xboxCpu = options.xboxGpu = {mockCpuStart, cachedIncrement};
            options.mirrorXboxCpu = true;
            if (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                bridgeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2) {
                options.visiblePrefixOnFailure = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
            } else if (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER &&
                       bridgeDesc.NumDescriptors > D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE) {
                options.visiblePrefixOnFailure = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
            }
        } else if (ScarlettGraphicsMockEnabled() &&
                   SyntheticCpuStagingMirrorEnabled() &&
                   fast &&
                   (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
                    bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
                   bridgeDesc.Flags == D3D12_DESCRIPTOR_HEAP_FLAG_NONE &&
                   cachedIncrement >= pc_compat::synthetic_descriptor::kMinSyntheticBytes &&
                   cachedIncrement <= pc_compat::kMaxTrackedDescriptorBytes &&
                   bridgeDesc.NumDescriptors > 0u) {
            const UINT64 mirrorBytes64 = UINT64{desc->NumDescriptors} * UINT64{cachedIncrement};
            if (mirrorBytes64 <= DeviceFastState::kMaxSingleCpuMirrorBytes) {
                syntheticCpuMirrorBytes = static_cast<size_t>(mirrorBytes64);
                syntheticCpuMirror = fast->AllocateCpuStagingMirror(syntheticCpuMirrorBytes);
                if (syntheticCpuMirror) {
                    options.xboxCpu = {reinterpret_cast<SIZE_T>(syntheticCpuMirror), cachedIncrement};
                    options.mirrorXboxCpu = true;
                }
            }
        }
        std::unique_ptr<pc_compat::ScarlettDescriptorBridge::Heap> translated;
        const HRESULT hr = CreateWithOomRetry(
            self, "CreateDescriptorHeap(bridge)", _ReturnAddress(),
            [&]() {
                translated.reset();
                return self->descriptors->CreateHeap(bridgeDesc, options, translated);
            });
        if (FAILED(hr) && syntheticCpuMirror && fast) {
            fast->ReleaseCpuStagingMirror(syntheticCpuMirror, syntheticCpuMirrorBytes);
            syntheticCpuMirror = nullptr;
        }
        pc_compat::Trace("[pc_compat] Scarlett descriptor bridge type=%u logical=%u visible=%u -> 0x%08lX",
                         static_cast<UINT>(desc->Type), desc->NumDescriptors,
                         translated ? translated->VisibleCount() : 0, static_cast<DWORD>(hr));
        if (translated && (bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
                           bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) {
            pc_compat::Trace("[pc_compat] Scarlett attachment heap type=%u base=0x%llX stride=%u count=%u",
                static_cast<UINT>(desc->Type), translated->CpuStart(),
                cachedIncrement, desc->NumDescriptors);
        }
        if (translated && bridgeDesc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            desc->NumDescriptors >= 65536u && self->activePassShared) {
            self->activePassShared->RegisterBindlessHeap(translated->CpuStart(), desc->NumDescriptors);
            pc_compat::Trace("[pc_compat][gbuffer] Registered bindless CBV/SRV/UAV heap base=0x%llX count=%u",
                static_cast<unsigned long long>(translated->CpuStart()), desc->NumDescriptors);
        }
        if (FAILED(hr)) {
            return hr;
        }
        auto* view = new (std::nothrow) ScarlettDescriptorHeap{
            GetScarlettDescriptorHeapVTable(), {}, 0, 1, self->descriptors, std::move(translated)};
        if (!view) {
            return E_OUTOFMEMORY;
        }
        const HRESULT result = ScarlettDescriptorHeap::QueryInterface(view, iid, out);
        ScarlettDescriptorHeap::Release(view);
        return result;
    }

    ComPtr<ID3D12DescriptorHeap> native;
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateDescriptorHeap(desktop)", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateDescriptorHeap(&nativeDesc, IID_PPV_ARGS(native.GetAddressOf()));
        });
    pc_compat::Trace("[pc_compat] Scarlett CreateDescriptorHeap type=%u count=%u flags=%u desktopFlags=%u -> 0x%08lX",
                     static_cast<UINT>(desc->Type), desc->NumDescriptors, static_cast<UINT>(desc->Flags),
                     static_cast<UINT>(nativeDesc.Flags), static_cast<DWORD>(hr));
    if (FAILED(hr)) {
        return hr;
    }
    auto* view = new (std::nothrow) ScarlettDescriptorHeap{
        GetScarlettDescriptorHeapVTable(), std::move(native), mockCpuStart, 1, {}, {}};
    if (!view) {
        return E_OUTOFMEMORY;
    }
    const HRESULT result = ScarlettDescriptorHeap::QueryInterface(view, iid, out);
    ScarlettDescriptorHeap::Release(view);
    return result;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandAllocator(
    ScarlettDevice* self, D3D12_COMMAND_LIST_TYPE type, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    const D3D12_COMMAND_LIST_TYPE desktopType = TranslateScarlettCommandListType(type);
    ComPtr<ID3D12CommandAllocator> native;
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateCommandAllocator", _ReturnAddress(),
        [&]() {
            native.Reset();
            return self->desktop->CreateCommandAllocator(desktopType, IID_PPV_ARGS(native.GetAddressOf()));
        });
    return FAILED(hr) ? hr : pc_compat::ScarlettCommandAllocator::Wrap(native.Get(), iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandList(
    ScarlettDevice* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState, REFIID iid, void** out)
{
    ID3D12CommandAllocator* const nativeAllocator = pc_compat::ScarlettCommandAllocator::Unwrap(allocator);
    ID3D12PipelineState* const nativeInitialState = UnwrapComputePipelineProxy(initialState);
    const D3D12_COMMAND_LIST_TYPE desktopType = TranslateScarlettCommandListType(type);
    return CreateWithOomRetry(
        self, "CreateCommandList", _ReturnAddress(),
        [&]() {
            if (out) {
                *out = nullptr;
            }
            return self->desktop->CreateCommandList(
                nodeMask, desktopType, nativeAllocator, nativeInitialState, iid, out);
        });
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandListX(
    void* device, const ScarlettCommandListDesc* desc, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* initialState, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !allocator) {
        return E_INVALIDARG;
    }

    void* const callerAddr = _ReturnAddress();
    const auto self = static_cast<ScarlettDevice*>(device);
    const D3D12_COMMAND_LIST_TYPE desktopType = TranslateScarlettCommandListType(desc->type);
    const bool privateIid = IsEqualIID(iid, kScarlettGraphicsCommandListIid);
    ComPtr<ID3D12GraphicsCommandList> native;
    // The wrapper covers the console recording path seen during startup.
    const bool startupType = desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT ||
                             desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    const bool mockPoolFlags = ScarlettGraphicsMockEnabled() &&
        IsEqualIID(iid, __uuidof(ID3D12GraphicsCommandList)) && desc->flags == 6;
    const bool poolView = mockPoolFlags && Enabled(L"PC_COMPAT_D3D12_COMMAND_STREAM");
    const bool graphicsBinding = self->pipelineRegistry && poolView && desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool computeBinding = self->computeRegistry && poolView &&
        (desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE || graphicsBinding);
    const bool needsScarlettView = privateIid || poolView;
    const bool startupFlags = startupType && ((privateIid && desc->flags == 2) || mockPoolFlags);
    if (desc->resourceBarrierBatchSize != 0 || (desc->flags != 0 && !startupFlags)) {
        return E_NOTIMPL;
    }
    if (graphicsBinding && initialState) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12CommandAllocator* const nativeAllocator = pc_compat::ScarlettCommandAllocator::Unwrap(allocator);
    const char* const listMethodTag = (desktopType == D3D12_COMMAND_LIST_TYPE_COPY)
        ? "CreateCommandListX(copy)"
        : "CreateCommandListX";
    const HRESULT hr = CreateWithOomRetry(
        self, listMethodTag, callerAddr,
        [&]() {
            if (needsScarlettView) {
                native.Reset();
            } else {
                *out = nullptr;
            }
            return self->desktop->CreateCommandList(
                desc->nodeMask, desktopType, nativeAllocator, initialState,
                needsScarlettView ? __uuidof(ID3D12GraphicsCommandList) : iid,
                needsScarlettView ? reinterpret_cast<void**>(native.GetAddressOf()) : out);
        });
    pc_compat::Trace("[pc_compat] Scarlett CreateCommandListX type=%u flags=0x%X nodeMask=%u -> 0x%08lX",
                     static_cast<UINT>(desc->type), desc->flags, desc->nodeMask, static_cast<DWORD>(hr));
    if (FAILED(hr) || !needsScarlettView) {
        return hr;
    }

    auto* view = new (std::nothrow) ScarlettCommandList(std::move(native), allocator, poolView, self->descriptors);
    if (!view) {
        MaybeLogDeviceFatalFailure(self, "CreateCommandListX(wrap)", E_OUTOFMEMORY, callerAddr, false);
        return E_OUTOFMEMORY;
    }
    view->resourceRegistry = self->resourceRegistry;
    view->umaUploader = self->umaUploader;
    view->srvBacking = self->srvBacking;
    if (self->indirectClampPass) {
        view->indirectClampPass = self->indirectClampPass;
    } else if (poolView && TranslatedOnlyModeEnabled() && self->desktop) {
        if (DeviceFastState* fastState = GetOrCreateDeviceFastState(self)) {
            view->indirectClampPass = fastState->EnsureIndirectClampPass(self->desktop.Get());
        }
    }
    if (graphicsBinding || computeBinding) {
        view->computeRegistry = self->computeRegistry;
        view->rootSignatureCatalog = self->rootSignatureCatalog;
    }
    if (view->desktop) {
        const wchar_t* typeTag = (desktopType == D3D12_COMMAND_LIST_TYPE_DIRECT) ? L"Direct" :
                                 (desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) ? L"Compute" :
                                 (desktopType == D3D12_COMMAND_LIST_TYPE_COPY) ? L"Copy" : L"Other";
        wchar_t lName[96]{};
        std::swprintf(lName, std::size(lName), L"ScarlettList_%ls_%p", typeTag, static_cast<void*>(view));
        static_cast<void>(view->desktop->SetName(lName));
    }
    if (graphicsBinding || computeBinding || desktopType == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
        view->activePassShared = self->activePassShared;
    }
    if (graphicsBinding) {
        view->pipelineRegistry = self->pipelineRegistry;
        view->descriptorReverseMap = self->descriptorReverseMap;
    }
    view->cachedFeatures = self->cachedFeatures;
    constexpr size_t capacityDwords = 256 * 1024;
    const bool nativeTransfers = Enabled(L"PC_COMPAT_D3D12_NATIVE_TRANSFERS");
    const auto* vtable = GetScarlettCommandListVTable(graphicsBinding, computeBinding, nativeTransfers);
    if (!view->stream.Initialize(vtable, capacityDwords)) {
        delete view;
        MaybeLogDeviceFatalFailure(self, "CreateCommandListX(stream)", E_OUTOFMEMORY, callerAddr, false);
        return E_OUTOFMEMORY;
    }
    view->TraceIdentity("create");
    *out = view;
    return S_OK;
}

void ScarlettDevice::FormatComputeHashHex(bool hasHash, const std::array<unsigned char, 16>& hash, char (&out)[33]) noexcept
{
    if (!hasHash) {
        std::memcpy(out, "none", 5u);
        return;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 16u; ++i) {
        out[i * 2u] = kHex[(hash[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = kHex[hash[i] & 0xFu];
    }
    out[32] = '\0';
}

namespace {

void StoreRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root,
    const void* blob,
    SIZE_T blobBytes) noexcept
{
    constexpr SIZE_T kMaxRootBlobBytes = 1024u * 1024u;
    if (!self || !root || !blob || blobBytes == 0u || blobBytes > kMaxRootBlobBytes) {
        return;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    if (!fast) {
        return;
    }
    ComPtr<IUnknown> canonical;
    const void* canonicalPtr = root;
    if (SUCCEEDED(root->QueryInterface(IID_PPV_ARGS(canonical.GetAddressOf()))) && canonical) {
        canonicalPtr = canonical.Get();
    }
    try {
        auto rec = std::make_shared<RootSigFastRecord>();
        rec->bytes.resize(blobBytes);
        std::memcpy(rec->bytes.data(), blob, blobBytes);
        pc_compat::ComputeSha256(rec->bytes.data(), rec->bytes.size(), rec->sha256.data());
        rec->isClearRootSig = (rec->sha256 == kClearRootSigSha256Bytes);
        rec->isScaleformRootSig = (rec->sha256 == kScaleformRootSigSha256Bytes);

        std::weak_ptr<DeviceFastState> weakFast = fast->weak_from_this();
        auto* sentinel = new (std::nothrow) DeviceFastRootSigSentinel(
            std::move(weakFast), root, canonicalPtr, false);
        if (sentinel) {
            (void)root->SetPrivateDataInterface(kDeviceFastRootSigSentinelGuid, sentinel);
            sentinel->Release();
        }

        std::unique_lock<std::shared_mutex> lock(fast->rootSigMutex);
        if (fast->rootSigCache.size() >= DeviceFastState::kMaxRootSigEntries) {
            fast->rootSigCache.clear();
        }
        fast->rootSigCache.insert_or_assign(root, rec);
        if (canonicalPtr != root) {
            fast->rootSigCache.insert_or_assign(canonicalPtr, std::move(rec));
        }
    } catch (...) {
    }
}

std::shared_ptr<const RootSigFastRecord> LookupRootSignatureFastRecord(
    const ScarlettDevice* self,
    ID3D12RootSignature* root) noexcept
{
    if (!self || !root) {
        return nullptr;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    if (!fast) {
        return nullptr;
    }
    try {
        {
            std::shared_lock<std::shared_mutex> lock(fast->rootSigMutex);
            const auto it = fast->rootSigCache.find(root);
            if (it != fast->rootSigCache.end()) {
                return it->second;
            }
        }
        ComPtr<IUnknown> canonical;
        if (SUCCEEDED(root->QueryInterface(IID_PPV_ARGS(canonical.GetAddressOf()))) &&
            canonical && canonical.Get() != static_cast<const void*>(root)) {
            std::shared_lock<std::shared_mutex> lock(fast->rootSigMutex);
            const auto it = fast->rootSigCache.find(canonical.Get());
            if (it != fast->rootSigCache.end()) {
                return it->second;
            }
        }
    } catch (...) {
    }
    return nullptr;
}

bool TryExtractEmbeddedRts0Chunk(
    const D3D12_SHADER_BYTECODE& cs,
    std::vector<uint8_t>& outBlob) noexcept
{
    outBlob.clear();
    if (!cs.pShaderBytecode || cs.BytecodeLength < 36u) {
        return false;
    }
    const auto* bytes = static_cast<const uint8_t*>(cs.pShaderBytecode);
    const size_t totalLen = cs.BytecodeLength;
    if (std::memcmp(bytes, "DXBC", 4u) != 0) {
        return false;
    }
    UINT32 version = 0u;
    UINT32 containerSize = 0u;
    UINT32 chunkCount = 0u;
    std::memcpy(&version, bytes + 20u, sizeof(version));
    std::memcpy(&containerSize, bytes + 24u, sizeof(containerSize));
    std::memcpy(&chunkCount, bytes + 28u, sizeof(chunkCount));
    if (version != 1u || containerSize < 36u || containerSize > totalLen ||
        chunkCount == 0u || chunkCount > 64u ||
        32u + static_cast<size_t>(chunkCount) * 4u > containerSize) {
        return false;
    }
    for (UINT32 i = 0u; i < chunkCount; ++i) {
        UINT32 chunkOff = 0u;
        std::memcpy(&chunkOff, bytes + 32u + static_cast<size_t>(i) * 4u, sizeof(chunkOff));
        if (chunkOff < 32u || static_cast<size_t>(chunkOff) + 8u > containerSize) {
            continue;
        }
        if (std::memcmp(bytes + chunkOff, "RTS0", 4u) != 0) {
            continue;
        }
        UINT32 chunkSize = 0u;
        std::memcpy(&chunkSize, bytes + chunkOff + 4u, sizeof(chunkSize));
        if (chunkSize < 24u || static_cast<size_t>(chunkOff) + 8u + static_cast<size_t>(chunkSize) > containerSize) {
            return false;
        }
        try {
            outBlob.resize(chunkSize);
            std::memcpy(outBlob.data(), bytes + chunkOff + 8u, chunkSize);
            return true;
        } catch (...) {
            outBlob.clear();
            return false;
        }
    }
    return false;
}

bool ResolveComputeRootSignatureContext(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    std::shared_ptr<const RootSigFastRecord>& outFastRecord,
    std::vector<uint8_t>& outFallbackBlob,
    std::array<uint8_t, 32>& outSha256) noexcept
{
    outFastRecord.reset();
    outFallbackBlob.clear();
    outSha256.fill(0u);

    if (self && rootSig) {
        outFastRecord = LookupRootSignatureFastRecord(self, rootSig);
        if (outFastRecord && !outFastRecord->bytes.empty()) {
            outSha256 = outFastRecord->sha256;
            return true;
        }
    }

    if (outFallbackBlob.empty()) {
        TryExtractEmbeddedRts0Chunk(cs, outFallbackBlob);
    }

    if (outFallbackBlob.empty()) {
        return false;
    }
    pc_compat::ComputeSha256(outFallbackBlob.data(), outFallbackBlob.size(), outSha256.data());
    return true;
}

void PopulateComputeTranslationOptions(
    const ScarlettDevice* self,
    ID3D12RootSignature* rootSig,
    const D3D12_SHADER_BYTECODE& cs,
    uint64_t callerRva,
    bool /*allowExtended*/,
    bool /*allowDiagnosticFallback*/,
    pc_compat::ComputeTranslationOptions& outOptions,
    std::shared_ptr<const RootSigFastRecord>& outFastRecordStorage,
    std::vector<uint8_t>& outRootBlobStorage,
    std::array<uint8_t, 32>& outRootSha256Storage) noexcept
{
    outOptions = {};
    outOptions.callerRva = callerRva;

    if (ResolveComputeRootSignatureContext(
            self, rootSig, cs, outFastRecordStorage, outRootBlobStorage, outRootSha256Storage)) {
        if (outFastRecordStorage && !outFastRecordStorage->bytes.empty()) {
            outOptions.serializedRootSignature = outFastRecordStorage->bytes.data();
            outOptions.serializedRootSignatureSize = outFastRecordStorage->bytes.size();
        } else {
            outOptions.serializedRootSignature = outRootBlobStorage.data();
            outOptions.serializedRootSignatureSize = outRootBlobStorage.size();
        }
        outOptions.rootSignatureSha256 = outRootSha256Storage.data();
    }
}

using pc_compat::translated_shader_cache::PackCache;

PackCache& ObservedTranslatedPack() noexcept
{
    auto& pack = PackCache::DefaultInstance();
    static const bool announced = [&pack]() noexcept {
        if (pack.IsLoaded()) {
            pc_compat::Trace("[pc_compat][translated-pack] startup %s", pack.FormatTelemetryLine().data());
        }
        return pack.IsLoaded();
    }();
    (void)announced;
    return pack;
}

void TraceTranslatedPack(const char* slot, const char* outcome, HRESULT hr,
                         std::atomic<uint64_t>& counter) noexcept
{
    if (pc_compat::ShouldSampleHotTrace(counter)) {
        pc_compat::Trace("[pc_compat][translated-pack] slot=%s result=%s hr=0x%08lX %s",
            slot, outcome, static_cast<DWORD>(hr), ObservedTranslatedPack().FormatTelemetryLine().data());
    }
}

bool ShouldDeclineComputeCache218(bool packLoaded, uint64_t callerRva) noexcept
{
    // This cache lookup's failure returns null to the caller, which then creates
    // the raw compute PSO at RVA 0x247FE66. Other device callers retain their old contract.
    if (!packLoaded || callerRva != 0x24800DBull) {
        return false;
    }
    // With persistent ID3D12PipelineLibrary1 + async background compilation in 0x1F0,
    // declining 0x218 defaults ON so translated .pcshp compute shaders activate with zero stall.
    static const bool retryRawCompute = []() noexcept {
        wchar_t value[2]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DECLINE_218_CACHE", value, 2u);
        if (len == 1u && value[0] == L'0') {
            return false;
        }
        return true;
    }();
    return retryRawCompute;
}

// Private marker IID for identifying our GDKX-aligned compute PSO proxy.
// {9E7B4F2A-3D61-4C8E-A512-7B904E2C11D4}
constexpr GUID kScarlettComputePsoProxyIid = {
    0x9e7b4f2au, 0x3d61u, 0x4c8eu, {0xa5u, 0x12u, 0x7bu, 0x90u, 0x4eu, 0x2cu, 0x11u, 0xd4u}};

// Unique COM identity returned immediately on cold-miss async compute PSO compilation.
// computeRegistry maps this distinct pointer to the real translated PSO once background compile lands.
// Must be 16-byte aligned with a 0x20-byte readable cache block at +0x10..+0x2F
// because the title's inlined GDKX SetPipelineState executes aligned vmovaps
// loads from [pPipelineState + 0x10] and [pPipelineState + 0x20].
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
class alignas(16) AsyncComputePsoIdentity final : public ID3D12PipelineState {
public:
    explicit AsyncComputePsoIdentity(ID3D12PipelineState* fallback) noexcept
        : fallback_(fallback)
    {
    }

    [[nodiscard]] ID3D12PipelineState* NativePipeline() const noexcept
    {
        return fallback_.Get();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (IsEqualIID(riid, kScarlettComputePsoProxyIid)) {
            AddRef();
            *ppv = this;
            return S_OK;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(riid, __uuidof(ID3D12PipelineState))) {
            AddRef();
            *ppv = static_cast<ID3D12PipelineState*>(this);
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return refs_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG rem = refs_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (rem == 0u) {
            pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().Unregister(
                static_cast<const void*>(this));
            delete this;
        }
        return rem;
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* dataSize, void* data) override
    {
        return fallback_ ? fallback_->GetPrivateData(guid, dataSize, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT dataSize, const void* data) override
    {
        return fallback_ ? fallback_->SetPrivateData(guid, dataSize, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override
    {
        return fallback_ ? fallback_->SetPrivateDataInterface(guid, data) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        return fallback_ ? fallback_->SetName(name) : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppvDevice) override
    {
        return fallback_ ? fallback_->GetDevice(riid, ppvDevice) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** ppBlob) override
    {
        return fallback_ ? fallback_->GetCachedBlob(ppBlob) : E_NOTIMPL;
    }

    // GDKX 261000 ID3D12PipelineState Xbox extension slots (+0x48..+0x68):
    //   +0x48 GetGraphicsDesc
    //   +0x50 GetComputeDesc
    //   +0x58 GetInformationX
    //   +0x60 SetOptionX
    //   +0x68 PatchShadersX
    virtual HRESULT STDMETHODCALLTYPE GetGraphicsDesc(
        void*, void*, UINT, void*, void*) noexcept
    {
        return E_NOTIMPL;
    }

    virtual HRESULT STDMETHODCALLTYPE GetComputeDesc(
        void*, void*, UINT) noexcept
    {
        return E_NOTIMPL;
    }

    virtual HRESULT STDMETHODCALLTYPE GetInformationX(
        UINT, UINT64, ID3DBlob** ppBlob) noexcept
    {
        if (ppBlob) {
            *ppBlob = nullptr;
        }
        return E_NOTIMPL;
    }

    virtual HRESULT STDMETHODCALLTYPE SetOptionX(
        UINT, UINT64, UINT, const void*) noexcept
    {
        return S_OK;
    }

    virtual HRESULT STDMETHODCALLTYPE PatchShadersX(
        const void*, const void*, const void*, const void*,
        const void*, const void*, const void*, const void*, UINT) noexcept
    {
        return E_NOTIMPL;
    }

private:
    std::atomic<ULONG> refs_{1u};
    alignas(16) const std::array<std::byte, 0x20> cacheStorage_{};
    ComPtr<ID3D12PipelineState> fallback_;
};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
static_assert(alignof(AsyncComputePsoIdentity) >= 16u);
static_assert(sizeof(AsyncComputePsoIdentity) >= 0x38u);

HRESULT WrapNativeComputePipelineForTitle(
    ID3D12PipelineState* nativePso,
    REFIID iid,
    void** out) noexcept
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!nativePso) {
        return E_INVALIDARG;
    }
    auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(nativePso);
    if (!proxy) {
        return E_OUTOFMEMORY;
    }
    const HRESULT hr = proxy->QueryInterface(iid, out);
    proxy->Release();
    return hr;
}

bool AsyncTranslatedPsoEnabled() noexcept
{
    static const bool enabled = []() noexcept {
        wchar_t value[2]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_ASYNC_TRANSLATED_PSO", value, 2u);
        return !(len == 1u && value[0] == L'0');
    }();
    return enabled;
}

uint32_t EffectiveTranslatedRejectFeatureMask(ScarlettDevice* self) noexcept
{
    uint32_t mask = pc_compat::translated_shader_cache::kRejectFeatureMaskWithStrides;
    if (pc_compat::translated_shader_cache::SlotMemoryOptInEnabledByEnv() && self && self->desktop) {
        DeviceFastState* fast = GetOrCreateDeviceFastState(self);
        if (fast && fast->IsTranslatedSlotMemoryReadyForPsoGate(self)) {
            mask &= ~pc_compat::translated_shader_cache::kFeatSlotMemory;
        } else {
            static std::atomic<bool> s_loggedGated{false};
            if (!s_loggedGated.exchange(true, std::memory_order_relaxed)) {
                pc_compat::Trace(
                    "[pc_compat][slot-memory] PC_COMPAT_D3D12_SLOT_MEMORY=1 ignored: "
                    "page directory runtime wiring not ready (refusing empty/unwired activation)");
            }
        }
    }
    if (pc_compat::translated_shader_cache::RootIndexedViewsOptInEnabledByEnv()) {
        mask &= ~pc_compat::translated_shader_cache::kFeatRootIndexedViews;
    }
    return mask;
}

void TraceTranslatedShaderAudit(
    const char* slotTag,
    const pc_compat::translated_shader_cache::ShaderAuditEntry& audit) noexcept
{
    if (!pc_compat::TraceEnabled()) {
        return;
    }
    if (audit.hitCount != 1u && (audit.hitCount & (audit.hitCount - 1u)) != 0u) {
        return;
    }
    static std::atomic<uint64_t> s_logged{0ull};
    const uint64_t seq = s_logged.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (seq > 128u && (seq & (seq - 1ull)) != 0ull) {
        return;
    }
    char sha16[17]{};
    for (size_t i = 0u; i < 8u; ++i) {
        std::snprintf(sha16 + i * 2u, 3u, "%02x", static_cast<unsigned>(audit.sourceSha256[i]));
    }
    pc_compat::Trace(
        "[pc_compat][translated-pack-audit] slot=%s stage=%u inPack=%u sha=%s feat=0x%03X rej=0x%03X hits=%u",
        slotTag ? slotTag : "?",
        static_cast<unsigned>(audit.stage),
        audit.foundInPack ? 1u : 0u,
        sha16,
        static_cast<unsigned>(audit.featureMask),
        static_cast<unsigned>(audit.rejectedFeatureBits),
        static_cast<unsigned>(audit.hitCount));
}

HRESULT TryCreateAsyncTranslatedCompute(
    ScarlettDevice* self,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc,
    UINT sourceSlot,
    REFIID iid,
    void** out) noexcept
try
{
    if (!self || !self->desktop || !self->computeRegistry || !desc.pRootSignature ||
        !AsyncTranslatedPsoEnabled() || !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return S_FALSE;
    }
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded()) {
        return S_FALSE;
    }
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    const auto* entry = pack.FindMatchingEntry(
        pc_compat::translated_shader_cache::Stage::Compute,
        desc.CS,
        EffectiveTranslatedRejectFeatureMask(self),
        &audit);
    if (!entry) {
        TraceTranslatedShaderAudit(sourceSlot == 0x218u ? "0x218" : "0x1F0", audit);
        return S_FALSE;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
    if (!compiler || !lib) {
        return S_FALSE;
    }

    auto acquirePlaceholderBase = [&]() -> ComPtr<ID3D12PipelineState> {
        ComPtr<ID3D12PipelineState> placeholderBase;
        {
            std::shared_lock<std::shared_mutex> lock(fast->genericComputeMutex);
            const auto it = fast->genericComputePsoCache.find(desc.pRootSignature);
            if (it != fast->genericComputePsoCache.end() && it->second) {
                placeholderBase = it->second->pipeline;
            }
        }
        if (!placeholderBase) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC native{};
            native.pRootSignature = desc.pRootSignature;
            if (FAILED(pc_compat::CreateGenericComputeReplacement(
                    self->desktop.Get(), native, IID_PPV_ARGS(placeholderBase.GetAddressOf()))) ||
                !placeholderBase) {
                return nullptr;
            }
            try {
                auto slot = std::make_shared<GenericComputePsoSlot>();
                slot->pipeline = placeholderBase;
                std::unique_lock<std::shared_mutex> lock(fast->genericComputeMutex);
                if (fast->genericComputePsoCache.size() < DeviceFastState::kMaxGenericComputeEntries) {
                    fast->genericComputePsoCache.try_emplace(desc.pRootSignature, std::move(slot));
                }
            } catch (...) {}
        }
        return placeholderBase;
    };

    if (pc_compat::translated_shader_cache::LazyTranslatedPsoEnabled()) {
        // Defer DXIL disk read, root signature synthesis, and native compute PSO
        // creation until first bind/dispatch via LazyComputePsoRegistry.
        ComPtr<ID3D12PipelineState> placeholderBase = acquirePlaceholderBase();
        if (!placeholderBase) {
            return S_FALSE;
        }
        auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(placeholderBase.Get());
        if (!proxy) {
            return E_OUTOFMEMORY;
        }
        const void* titlePsoKey = static_cast<const void*>(proxy);
        pc_compat::translated_shader_cache::LazyComputeDescriptor lazyDesc{
            entry, self->desktop, &pack, lib, compiler};
        if (!pc_compat::translated_shader_cache::LazyComputePsoRegistry::Global().RegisterLazy(
                titlePsoKey, std::move(lazyDesc))) {
            proxy->Release();
            return S_FALSE;
        }
        const pc_compat::ComputeShaderInspection inspection = pc_compat::InspectComputeShader(desc.CS);
        ScarlettDevice::RegisterComputePipelineObject(
            self, proxy, desc.pRootSignature, true, false, &inspection, sourceSlot);
        *out = static_cast<ID3D12PipelineState*>(proxy);
        return S_OK;
    }

    ComPtr<ID3D12RootSignature> translatedRoot;
    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> plan;
    auto dxil = std::make_shared<std::vector<uint8_t>>();
    if (FAILED(pack.PrepareComputeFromEntry(self->desktop.Get(), *entry, translatedRoot, plan, *dxil)) ||
        !translatedRoot || !plan || dxil->empty()) {
        return S_FALSE;
    }
    pack.NoteEagerRegistered();

    wchar_t keyBuf[96]{};
    pc_compat::translated_shader_cache::detail::FormatPsoCacheKeyName(
        keyBuf, L'C', plan->sourceSha256, nullptr, static_cast<uint64_t>(plan->featureMask));
    std::wstring cacheKey(keyBuf);

    D3D12_COMPUTE_PIPELINE_STATE_DESC inlineDesc{};
    inlineDesc.pRootSignature = translatedRoot.Get();
    inlineDesc.CS = {dxil->data(), dxil->size()};
    ComPtr<ID3D12PipelineState> warmPso;
    if (SUCCEEDED(lib->TryLoadCompute(cacheKey.c_str(), inlineDesc, IID_PPV_ARGS(warmPso.GetAddressOf()))) && warmPso) {
        pack.NoteExternalComputePsoResult(true, true);
        const HRESULT wrapHr = WrapNativeComputePipelineForTitle(warmPso.Get(), iid, out);
        if (FAILED(wrapHr)) {
            return wrapHr;
        }
        const pc_compat::ComputeShaderInspection inspection = pc_compat::InspectComputeShader(desc.CS);
        ScarlettDevice::RegisterComputePipelineObject(
            self, *out, desc.pRootSignature, false, true, &inspection, sourceSlot,
            translatedRoot.Get(), plan, warmPso.Get());
        return S_OK;
    }

    // Cold miss: return unique lightweight identity immediately (zero startup stall)
    // and compile the real translated DXIL PSO on the background worker pool.
    ComPtr<ID3D12PipelineState> placeholderBase = acquirePlaceholderBase();
    if (!placeholderBase) {
        return S_FALSE;
    }

    auto* proxy = new (std::nothrow) AsyncComputePsoIdentity(placeholderBase.Get());
    if (!proxy) {
        return E_OUTOFMEMORY;
    }
    const void* titlePsoKey = static_cast<const void*>(proxy);
    const pc_compat::ComputeShaderInspection inspection = pc_compat::InspectComputeShader(desc.CS);
    ScarlettDevice::RegisterComputePipelineObject(
        self, proxy, desc.pRootSignature, true, false, &inspection, sourceSlot);
    *out = static_cast<ID3D12PipelineState*>(proxy);

    ComPtr<ID3D12Device> desktopKeep = self->desktop;
    auto registryKeep = self->computeRegistry;
    const HRESULT subHr = compiler->Submit(
        std::move(cacheKey),
        [translatedRoot, dxil](pc_compat::translated_shader_cache::TranslatedPipelineLibrary& l,
                               const wchar_t* name,
                               ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = translatedRoot.Get();
            d.CS = {dxil->data(), dxil->size()};
            return l.TryLoadCompute(name, d, IID_PPV_ARGS(outPso.GetAddressOf()));
        },
        [desktopKeep, translatedRoot, dxil](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = translatedRoot.Get();
            d.CS = {dxil->data(), dxil->size()};
            const HRESULT hr = desktopKeep->CreateComputePipelineState(&d, IID_PPV_ARGS(outPso.GetAddressOf()));
            if (FAILED(hr) && IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                LogDeviceFatalFailureSlow(desktopKeep.Get(), nullptr, "AsyncTranslatedComputePso", hr, nullptr, false);
            }
            return hr;
        },
        [registryKeep, titlePsoKey, translatedRoot, plan](HRESULT hr, ComPtr<ID3D12PipelineState> built) {
            auto& p = ObservedTranslatedPack();
            if (SUCCEEDED(hr) && built) {
                p.NoteExternalComputePsoResult(true, false);
                (void)registryKeep->AttachTranslatedOverlay(titlePsoKey, built.Get(), translatedRoot.Get(), plan);
            } else {
                p.NoteExternalComputePsoResult(false, false);
            }
        },
        /*sync=*/false, /*highPriority=*/false);
    if (FAILED(subHr)) {
        pack.NoteExternalComputePsoResult(false, false);
    }
    return S_OK;
}
catch (...) {
    return S_FALSE;
}

void TranslateScarlettGraphicsPsoFormats(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT clampedRts = (std::min)(
        desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
    desc.NumRenderTargets = clampedRts;
    DeviceFastState* fast = self ? GetOrCreateDeviceFastState(self) : nullptr;
    auto supportsRtFormat = [&](DXGI_FORMAT candidate) noexcept -> bool {
        if (!self || !self->desktop || candidate == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
        const bool ok = fast
            ? fast->QueryFormatSupportCached(self->desktop.Get(), candidate, support)
            : (support.Format = candidate,
               SUCCEEDED(self->desktop->CheckFeatureSupport(
                   D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))));
        return ok && ((support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0);
    };
    auto resolveConcreteRtvFormat = [](DXGI_FORMAT fmt) noexcept -> DXGI_FORMAT {
        switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R32G32B32_TYPELESS:    return DXGI_FORMAT_R32G32B32_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R8G8_TYPELESS:         return DXGI_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
        case DXGI_FORMAT_R8_TYPELESS:           return DXGI_FORMAT_R8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
            return DXGI_FORMAT_R8_UINT;
        default:
            return fmt;
        }
    };
    for (UINT i = 0u; i < clampedRts; ++i) {
        DXGI_FORMAT fmt = TranslateScarlettFormatToDesktop(
            desc.RTVFormats[i], ScarlettFormatUse::RenderTarget);
        fmt = resolveConcreteRtvFormat(fmt);
        if (fmt == DXGI_FORMAT_B4G4R4A4_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM) {
            if (self && self->desktop && !supportsRtFormat(fmt)) {
                fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        } else if (fmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) {
            if (!self || !self->desktop || !supportsRtFormat(fmt)) {
                fmt = DXGI_FORMAT_R11G11B10_FLOAT;
            }
        }
        desc.RTVFormats[i] = fmt;
    }
    for (UINT i = clampedRts; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = DXGI_FORMAT_UNKNOWN;
    }
    if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
        if (static_cast<UINT>(desc.DSVFormat) == pc_compat::kScarlettDxgiFormatR16_UNORM_X8_TYPELESS) {
            desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        } else {
            DXGI_FORMAT dsvFmt = TranslateScarlettFormatToDesktop(
                desc.DSVFormat, ScarlettFormatUse::DepthStencil);
            switch (dsvFmt) {
            case DXGI_FORMAT_R32G8X24_TYPELESS:
            case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
                dsvFmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                break;
            case DXGI_FORMAT_R24G8_TYPELESS:
            case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
                dsvFmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
                break;
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_R32_FLOAT:
                dsvFmt = DXGI_FORMAT_D32_FLOAT;
                break;
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_R16_UNORM:
                dsvFmt = DXGI_FORMAT_D16_UNORM;
                break;
            default:
                break;
            }
            desc.DSVFormat = dsvFmt;
        }
    }
}

void ClampScarlettGraphicsPsoSampleDesc(
    ScarlettDevice* self,
    D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept
{
    const UINT requestedCount = desc.SampleDesc.Count;
    if (requestedCount <= 1u) {
        desc.SampleDesc = {1u, 0u};
        return;
    }
    if (!self || !self->desktop) {
        desc.SampleDesc = {requestedCount, 0u};
        return;
    }
    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    auto supportsAllActiveTargets = [&](UINT count) noexcept -> bool {
        bool anyTarget = false;
        for (UINT i = 0u; i < desc.NumRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            const DXGI_FORMAT rtFmt = desc.RTVFormats[i];
            if (rtFmt == DXGI_FORMAT_UNKNOWN) {
                continue;
            }
            anyTarget = true;
            const bool ok = fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), rtFmt, count)
                : false;
            if (!ok) {
                return false;
            }
        }
        if (desc.DSVFormat != DXGI_FORMAT_UNKNOWN) {
            anyTarget = true;
            const bool ok = fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), desc.DSVFormat, count)
                : false;
            if (!ok) {
                return false;
            }
        }
        if (!anyTarget) {
            return fast
                ? fast->QueryMsaaSampleCountCached(self->desktop.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, count)
                : false;
        }
        return true;
    };
    UINT selectedCount = 1u;
    if (supportsAllActiveTargets(requestedCount)) {
        selectedCount = requestedCount;
    } else {
        for (const UINT candidate : {16u, 8u, 4u, 2u}) {
            if (candidate < requestedCount && supportsAllActiveTargets(candidate)) {
                selectedCount = candidate;
                break;
            }
        }
    }
    desc.SampleDesc = {selectedCount, 0u};
}

void ScheduleTranslatedGraphicsOverlayFromEntries(
    ScarlettDevice* self,
    const pc_compat::translated_shader_cache::PackIndexEntry* primaryEntry,
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry,
    bool isMesh,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& graphicsDesc,
    const D3D12_DEPTH_STENCIL_DESC1& depthStencil1,
    bool requestedDepthBounds,
    const void* titlePsoKey) noexcept
try
{
    if (!self || !self->desktop || !self->pipelineRegistry || !primaryEntry || !titlePsoKey) {
        return;
    }
    auto& pack = ObservedTranslatedPack();
    const bool hasPs = (psEntry != nullptr);

    DeviceFastState* fast = GetOrCreateDeviceFastState(self);
    if (isMesh) {
        const bool meshSupported = fast
            ? fast->QueryMeshShaderSupportedCached(self->desktop.Get())
            : false;
        if (!meshSupported) {
            pack.NoteGfxSchedRejectStage();
            return;
        }
    }
    const bool depthBoundsSupported = requestedDepthBounds
        ? (fast ? fast->QueryDepthBoundsTestSupportedCached(self->desktop.Get()) : false)
        : false;
    const bool useDepthStencil1 = requestedDepthBounds && depthBoundsSupported;
    if (requestedDepthBounds && !depthBoundsSupported) {
        // Adapter lacks DepthBoundsTestSupported; clear DepthBoundsTestEnable and still compile.
        pack.NoteGfxSchedRejectDepthBounds();
    }

    std::shared_ptr<pc_compat::translated_shader_cache::TranslatedPipelineLibrary> lib;
    auto compiler = fast ? fast->EnsureTranslatedCompiler(self->desktop.Get(), &lib) : nullptr;
    if (!compiler || !lib) {
        pack.NoteGfxSchedRejectPrep();
        return;
    }

    using pc_compat::translated_shader_cache::AsyncPsoCompiler;
    using pc_compat::translated_shader_cache::TranslatedPipelineLibrary;
    using LazyGfxSpec = pc_compat::translated_gfx::LazyGraphicsPsoSpec;
    using LazyGfxMaterializer = pc_compat::translated_gfx::LazyGraphicsPsoMaterializer;
    using Registry = pc_compat::scarlett_pipeline::GraphicsPipelineRegistry;

    struct PreparedGfx {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
        std::shared_ptr<const pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate> tmpl;
        std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedGraphicsPlan> plan;
        bool loadedFromLibrary = false;
    };
    auto spec = std::make_shared<LazyGfxSpec>();
    spec->desc = graphicsDesc;
    spec->desc.pRootSignature = nullptr;
    spec->desc.VS = {};
    spec->desc.PS = {};
    spec->desc.DS = {};
    spec->desc.HS = {};
    spec->desc.GS = {};
    spec->desc.StreamOutput = {};
    spec->desc.CachedPSO = {};
    spec->depthStencil1 = depthStencil1;
    spec->depthStencil1.DepthBoundsTestEnable = useDepthStencil1 ? TRUE : FALSE;
    spec->primaryEntry = primaryEntry;
    spec->psEntry = psEntry;
    spec->isMesh = isMesh;
    spec->useDepthStencil1 = useDepthStencil1;
    TranslateScarlettGraphicsPsoFormats(self, spec->desc);
    ClampScarlettGraphicsPsoSampleDesc(self, spec->desc);
    pc_compat::translated_shader_cache::detail::SanitizeIntegerRtBlend(spec->desc);
    if (!isMesh) {
        spec->desc.PrimitiveTopologyType =
            pc_compat::translated_shader_cache::detail::SanitizeGraphicsPrimitiveTopologyType(
                spec->desc.PrimitiveTopologyType);
    }
    if (!isMesh && spec->desc.InputLayout.NumElements > 0u && spec->desc.InputLayout.pInputElementDescs) {
        const UINT n = (std::min)(spec->desc.InputLayout.NumElements, 32u);
        spec->inputElements.resize(n);
        spec->semanticNames.resize(n);
        for (UINT i = 0u; i < n; ++i) {
            spec->inputElements[i] = spec->desc.InputLayout.pInputElementDescs[i];
            if (spec->inputElements[i].SemanticName) {
                char nameBuf[64]{};
                if (pc_compat::detail::SehCopyCurrentProcessMemory(
                        nameBuf, spec->inputElements[i].SemanticName, sizeof(nameBuf) - 1u)) {
                    nameBuf[sizeof(nameBuf) - 1u] = '\0';
                    spec->semanticNames[i] = nameBuf;
                }
            }
        }
    }
    spec->FixupInputLayoutPointers();
    const std::shared_ptr<const LazyGfxSpec> constSpec = std::move(spec);

    const auto binding = self->pipelineRegistry->Find(titlePsoKey);
    if (!binding || !binding->translatedOverlay.Slot()) {
        pack.NoteGfxSchedRejectPrep();
        return;
    }
    const auto& slot = binding->translatedOverlay.Slot();
    const auto materializer = fast ? fast->lazyGfxMaterializer : nullptr;

    if (TranslatedOnlyModeEnabled() && hasPs && constSpec->desc.NumRenderTargets == 1u &&
        Registry::AlternateRtvColorSpace(constSpec->desc.RTVFormats[0]) != DXGI_FORMAT_UNKNOWN &&
        materializer) {
        slot->SetColorSpaceFactory(
            [constSpec, desktop = self->desktop,
             weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
             weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib)]
            (const Registry::TranslatedOverlay& base, DXGI_FORMAT format)
                -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) {
                    return {};
                }
                const auto library = weakLibrary.lock();
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const auto onFatal = [desktop](const char* tag, HRESULT hr) {
                    if (IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        LogDeviceFatalFailureSlow(desktop.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                const HRESULT hr = mat->MaterializeColorSpaceVariant(
                    desktop.Get(), ObservedTranslatedPack(), library, constSpec,
                    base.root.Get(), *base.plan, format, variant, onFatal);
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) {
                    return {};
                }
                return std::make_shared<Registry::TranslatedOverlay>(
                    Registry::TranslatedOverlay{
                        std::move(variant.pipeline),
                        std::move(variant.rootSignature),
                        std::move(variant.plan)});
            });
    }
    if (TranslatedOnlyModeEnabled() && materializer) {
        slot->SetTargetVariantFactory(
            [constSpec, desktop = self->desktop,
             weakMat = std::weak_ptr<LazyGfxMaterializer>(materializer),
             weakLibrary = std::weak_ptr<TranslatedPipelineLibrary>(lib)]
            (const Registry::TranslatedOverlay& base, const Registry::GraphicsTargetSignature& sig)
                -> std::shared_ptr<const Registry::TranslatedOverlay> {
                const auto mat = weakMat.lock();
                if (!mat || !base.root || !base.plan) {
                    return {};
                }
                const auto library = weakLibrary.lock();
                pc_compat::translated_gfx::GraphicsTargetSignature gfxSig{};
                gfxSig.numRtvs = sig.numRtvs;
                for (UINT i = 0u; i < 8u; ++i) {
                    gfxSig.rtvFormats[i] = sig.rtvFormats[i];
                }
                gfxSig.dsvFormat = sig.dsvFormat;
                gfxSig.sampleCount = sig.sampleCount;
                pc_compat::translated_gfx::MaterializedGraphicsPso variant{};
                const auto onFatal = [desktop](const char* tag, HRESULT hr) {
                    if (IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                        LogDeviceFatalFailureSlow(desktop.Get(), nullptr, tag, hr, nullptr, false);
                    }
                };
                const HRESULT hr = mat->MaterializeTargetVariant(
                    desktop.Get(), ObservedTranslatedPack(), library, constSpec,
                    base.root.Get(), *base.plan, gfxSig, variant, onFatal);
                if (FAILED(hr) || !variant.pipeline || !variant.rootSignature || !variant.plan) {
                    return {};
                }
                return std::make_shared<Registry::TranslatedOverlay>(
                    Registry::TranslatedOverlay{
                        std::move(variant.pipeline),
                        std::move(variant.rootSignature),
                        std::move(variant.plan)});
            });
    }

    if (pc_compat::translated_shader_cache::LazyTranslatedPsoEnabled()) {
        if (!materializer) {
            pack.NoteGfxSchedRejectPrep();
            return;
        }
        const std::weak_ptr<LazyGfxMaterializer> weakMat = materializer;
        const std::weak_ptr<TranslatedPipelineLibrary> weakLib = lib;
        const std::weak_ptr<AsyncPsoCompiler> weakCompiler = compiler;
        const std::weak_ptr<Registry::TranslatedOverlaySlot> weakSlot = slot;
        ComPtr<ID3D12Device> desktopKeep = self->desktop;
        if (!self->pipelineRegistry->AttachTranslatedLazyCompileStatus(
                titlePsoKey,
                [weakMat, weakLib, weakCompiler, weakSlot, desktopKeep = std::move(desktopKeep),
                 constSpec]() mutable -> HRESULT {
                    const auto mat = weakMat.lock();
                    if (!mat) {
                        return E_FAIL;
                    }
                    const auto libRef = weakLib.lock();
                    const auto compRef = weakCompiler.lock();
                    const auto onFatal = [desktopKeep](const char* tag, HRESULT hr) {
                        if (IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                            LogDeviceFatalFailureSlow(desktopKeep.Get(), nullptr, tag, hr, nullptr, false);
                        }
                    };
                    return mat->MaterializeOnFirstBind(
                        desktopKeep.Get(),
                        ObservedTranslatedPack(),
                        libRef,
                        compRef,
                        constSpec,
                        [weakSlot, constSpec](HRESULT hr, pc_compat::translated_gfx::MaterializedGraphicsPso built) {
                            if (SUCCEEDED(hr) && built.pipeline && built.rootSignature && built.plan) {
                                if (const auto targetSlot = weakSlot.lock()) {
                                    targetSlot->Publish(std::make_shared<Registry::TranslatedOverlay>(
                                        Registry::TranslatedOverlay{
                                            std::move(built.pipeline),
                                            std::move(built.rootSignature),
                                            std::move(built.plan)}));
                                }
                                return;
                            }
                            if (const auto targetSlot = weakSlot.lock()) {
                                if (!IsFatalDeviceFailureHr(hr)) {
                                    targetSlot->ResetLazyCompileOnFailure();
                                }
                            }
                            static std::atomic<uint64_t> s_failLogCount{0ull};
                            if (pc_compat::TraceEnabled() && pc_compat::ShouldSampleHotTrace(s_failLogCount)) {
                                pc_compat::Trace(
                                    "[pc_compat][translated-gfx-compile-fail] isMesh=%u hasPs=%u ds1=%u nRt=%u rtv0=%u dsv=%u topo=%u hr=0x%08lX",
                                    constSpec->isMesh ? 1u : 0u, constSpec->psEntry ? 1u : 0u,
                                    constSpec->useDepthStencil1 ? 1u : 0u,
                                    constSpec->desc.NumRenderTargets, static_cast<UINT>(constSpec->desc.RTVFormats[0]),
                                    static_cast<UINT>(constSpec->desc.DSVFormat),
                                    static_cast<UINT>(constSpec->desc.PrimitiveTopologyType),
                                    static_cast<DWORD>(hr));
                            }
                        },
                        pc_compat::translated_shader_cache::LazyTranslatedPsoSyncOnFirstBind(),
                        onFatal);
                },
                slot.get())) {
            pack.NoteGfxSchedRejectPrep();
            return;
        }
        pack.NoteLazyRegistered();
        lib->NoteLazyRegistered();
        return;
    }

    const std::weak_ptr<DeviceFastState> weakFast = fast->weak_from_this();
    const auto prepare = [weakFast](ID3D12Device* desktop, const LazyGfxSpec& fixed, PreparedGfx& job) {
        job.desc = fixed.desc;
        if (const auto fastState = weakFast.lock()) {
            job.tmpl = fastState->GetOrPrepareTranslatedGraphicsTemplate(
                desktop, ObservedTranslatedPack(), *fixed.primaryEntry, fixed.psEntry, fixed.isMesh);
        } else {
            pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate rawTmpl{};
            if (ObservedTranslatedPack().PrepareGraphicsTemplateFromEntries(
                    desktop, *fixed.primaryEntry, fixed.psEntry, fixed.isMesh, rawTmpl) == S_OK) {
                try {
                    job.tmpl = std::make_shared<
                        const pc_compat::translated_shader_cache::PackCache::PreparedGraphicsTemplate>(
                        std::move(rawTmpl));
                } catch (...) {
                    job.tmpl.reset();
                }
            }
        }
        if (!job.tmpl || !job.tmpl->translatedRoot || !job.tmpl->basePlanTemplate ||
            job.tmpl->primaryDxil.empty() || (fixed.psEntry && job.tmpl->psDxil.empty())) {
            return false;
        }
        if (fixed.isMesh) {
            job.desc.PrimitiveTopologyType =
                pc_compat::translated_shader_cache::detail::ResolveMeshOutputTopologyType(
                    job.tmpl->primaryDxil, job.desc.PrimitiveTopologyType);
        } else {
            job.desc.PrimitiveTopologyType =
                pc_compat::translated_shader_cache::detail::SanitizeGraphicsPrimitiveTopologyType(
                    job.desc.PrimitiveTopologyType);
        }
        job.plan = pc_compat::translated_shader_cache::PackCache::CloneGraphicsPlanWithFixedState(
            *job.tmpl->basePlanTemplate, job.desc, fixed.isMesh);
        if (!job.plan) {
            return false;
        }
        job.desc.pRootSignature = job.tmpl->translatedRoot.Get();
        job.desc.VS = {job.tmpl->primaryDxil.data(), job.tmpl->primaryDxil.size()};
        job.desc.PS = fixed.psEntry ? D3D12_SHADER_BYTECODE{job.tmpl->psDxil.data(), job.tmpl->psDxil.size()}
                                   : D3D12_SHADER_BYTECODE{};
        return true;
    };
    PreparedGfx prepared;
    if (!prepare(self->desktop.Get(), *constSpec, prepared)) {
        pack.NoteGfxSchedRejectPrep();
        return;
    }
    pack.NoteEagerRegistered();

    wchar_t keyBuf[96]{};
    const uint64_t stateHash = pc_compat::translated_shader_cache::detail::HashGraphicsFixedState(
        prepared.desc, useDepthStencil1);
    pc_compat::translated_shader_cache::detail::FormatPsoCacheKeyName(
        keyBuf, prepared.plan->PipelineCacheTag(), prepared.plan->primarySha256,
        hasPs ? &prepared.plan->psSha256 : nullptr, stateHash);

    const auto buildPipelineStream = [](const LazyGfxSpec& fixed, const PreparedGfx& j,
                                         std::array<std::byte, 1024u>& storage) -> D3D12_PIPELINE_STATE_STREAM_DESC {
        D3D12_RT_FORMAT_ARRAY formats{};
        const UINT nRt = (std::min)(j.desc.NumRenderTargets, static_cast<UINT>(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT));
        std::copy_n(j.desc.RTVFormats, nRt, formats.RTFormats);
        formats.NumRenderTargets = nRt;
        size_t length = 0u;
        const auto append = [&]<typename T>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& value) {
            static_assert(alignof(T) <= alignof(void*));
            constexpr size_t payload = (sizeof(type) + alignof(T) - 1u) & ~(alignof(T) - 1u);
            constexpr size_t step = (payload + sizeof(value) + alignof(void*) - 1u) & ~(alignof(void*) - 1u);
            if (length + step > storage.size()) {
                return;
            }
            std::memcpy(storage.data() + length, &type, sizeof(type));
            std::memcpy(storage.data() + length + payload, &value, sizeof(value));
            length += step;
        };
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, j.desc.pRootSignature);
        if (fixed.isMesh) {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS,
                   j.desc.VS);
        } else {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, j.desc.VS);
        }
        if (fixed.psEntry) {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, j.desc.PS);
        }
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, j.desc.BlendState);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, j.desc.SampleMask);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, j.desc.RasterizerState);
        if (fixed.useDepthStencil1) {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, fixed.depthStencil1);
        } else {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, j.desc.DepthStencilState);
        }
        if (!fixed.isMesh) {
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, j.desc.InputLayout);
            append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, j.desc.IBStripCutValue);
        }
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, j.desc.PrimitiveTopologyType);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, j.desc.DSVFormat);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, j.desc.SampleDesc);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, j.desc.NodeMask);
        append(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS, j.desc.Flags);
        return {length, storage.data()};
    };

    const auto tryLoad = [buildPipelineStream](TranslatedPipelineLibrary& library, const wchar_t* name,
                                               const LazyGfxSpec& fixed, const PreparedGfx& job,
                                               ComPtr<ID3D12PipelineState>& outPso) {
        if (fixed.isMesh || fixed.useDepthStencil1) {
            alignas(void*) std::array<std::byte, 1024u> storage{};
            const auto nativeStream = buildPipelineStream(fixed, job, storage);
            return library.TryLoadPipeline(name, nativeStream, IID_PPV_ARGS(outPso.GetAddressOf()));
        }
        return library.TryLoadGraphics(name, job.desc, IID_PPV_ARGS(outPso.GetAddressOf()));
    };
    ComPtr<ID3D12PipelineState> warmPso;
    if (SUCCEEDED(tryLoad(*lib, keyBuf, *constSpec, prepared, warmPso)) && warmPso) {
        (void)self->pipelineRegistry->AttachTranslatedOverlay(
            titlePsoKey, warmPso.Get(), prepared.tmpl->translatedRoot.Get(), prepared.plan);
        pack.NoteExternalGraphicsPsoResult(isMesh, true, true);
        return;
    }

    const std::weak_ptr<Registry::TranslatedOverlaySlot> weakSlot = slot;
    ComPtr<ID3D12Device> desktopKeep = self->desktop;
    std::wstring cacheKey(keyBuf);
    const auto submit = [buildPipelineStream, tryLoad](AsyncPsoCompiler& owner, std::wstring key,
            const ComPtr<ID3D12Device>& desktop, const std::shared_ptr<const LazyGfxSpec>& fixed,
            const std::weak_ptr<Registry::TranslatedOverlaySlot>& target, PreparedGfx&& data,
            bool highPriority) {
        // Moving the vectors transfers the buffers addressed by the native descriptor.
        auto job = std::make_shared<PreparedGfx>(std::move(data));
        AsyncPsoCompiler::LoadFn load;
        if (highPriority) {
            // Another title PSO may have populated the library while this slot was dormant.
            load = [tryLoad, fixed, job](TranslatedPipelineLibrary& library, const wchar_t* name,
                                         ComPtr<ID3D12PipelineState>& outPso) {
                const HRESULT hr = tryLoad(library, name, *fixed, *job, outPso);
                job->loadedFromLibrary = SUCCEEDED(hr) && outPso;
                return hr;
            };
        }
        const HRESULT submitHr = owner.Submit(
            std::move(key), load,
            [desktop, fixed, job, buildPipelineStream](ComPtr<ID3D12PipelineState>& outPso) -> HRESULT {
                if (fixed->isMesh || fixed->useDepthStencil1) {
                    ComPtr<ID3D12Device2> dev2;
                    const HRESULT qi = desktop.As(&dev2);
                    if (SUCCEEDED(qi) && dev2) {
                        alignas(void*) std::array<std::byte, 1024u> storage{};
                        const auto nativeStream = buildPipelineStream(*fixed, *job, storage);
                        const HRESULT hr = dev2->CreatePipelineState(&nativeStream, IID_PPV_ARGS(outPso.GetAddressOf()));
                        if (FAILED(hr) && IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                            LogDeviceFatalFailureSlow(desktop.Get(), nullptr, "AsyncTranslatedGraphicsStreamPso", hr, nullptr, false);
                        }
                        return hr;
                    }
                    if (fixed->isMesh) {
                        return DXGI_ERROR_UNSUPPORTED;
                    }
                }
                const HRESULT hr = desktop->CreateGraphicsPipelineState(&job->desc, IID_PPV_ARGS(outPso.GetAddressOf()));
                if (FAILED(hr) && IsFatalDeviceFailureHr(hr)) [[unlikely]] {
                    LogDeviceFatalFailureSlow(desktop.Get(), nullptr, "AsyncTranslatedGraphicsPso", hr, nullptr, false);
                }
                return hr;
            },
            [target, fixed, job](HRESULT hr, ComPtr<ID3D12PipelineState> built) {
                auto& p = ObservedTranslatedPack();
                if (SUCCEEDED(hr) && built) {
                    p.NoteExternalGraphicsPsoResult(fixed->isMesh, true, job->loadedFromLibrary);
                    if (const auto targetSlot = target.lock()) {
                        targetSlot->Publish(std::make_shared<Registry::TranslatedOverlay>(
                            Registry::TranslatedOverlay{std::move(built), job->tmpl->translatedRoot, job->plan}));
                    }
                    return;
                }
                p.NoteExternalGraphicsPsoResult(fixed->isMesh, false, false);
                static std::atomic<uint64_t> s_failLogCount{0ull};
                if (pc_compat::TraceEnabled() && pc_compat::ShouldSampleHotTrace(s_failLogCount)) {
                    pc_compat::Trace(
                        "[pc_compat][translated-gfx-compile-fail] isMesh=%u hasPs=%u ds1=%u nRt=%u rtv0=%u dsv=%u topo=%u hr=0x%08lX",
                        fixed->isMesh ? 1u : 0u, fixed->psEntry ? 1u : 0u, fixed->useDepthStencil1 ? 1u : 0u,
                        job->desc.NumRenderTargets, static_cast<UINT>(job->desc.RTVFormats[0]),
                        static_cast<UINT>(job->desc.DSVFormat),
                        static_cast<UINT>(job->desc.PrimitiveTopologyType),
                        static_cast<DWORD>(hr));
                }
            },
            /*sync=*/false, highPriority);
        if (FAILED(submitHr)) {
            ObservedTranslatedPack().NoteGfxSchedRejectPrep();
        }
    };

    static const bool eager = []() noexcept {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"PC_COMPAT_D3D12_EAGER_GFX_PSO", value, 2u) == 1u && value[0] == L'1';
    }();
    if (eager) {
        submit(*compiler, std::move(cacheKey), desktopKeep, constSpec, weakSlot, std::move(prepared),
               /*highPriority=*/false);
        return;
    }

    // The default pack's index stays immutable for the process lifetime.
    // Only fixed state and index pointers survive a cold registration.
    const std::weak_ptr<AsyncPsoCompiler> weakCompiler = compiler;
    if (!self->pipelineRegistry->AttachTranslatedLazyCompile(
            titlePsoKey,
            [weakCompiler, weakSlot, desktopKeep = std::move(desktopKeep), constSpec,
             cacheKey = std::move(cacheKey), prepare, submit]() mutable {
                const auto owner = weakCompiler.lock();
                if (!owner) {
                    return;
                }
                PreparedGfx onDemand;
                if (!prepare(desktopKeep.Get(), *constSpec, onDemand)) {
                    ObservedTranslatedPack().NoteGfxSchedRejectPrep();
                    return;
                }
                submit(*owner, std::move(cacheKey), desktopKeep, constSpec, weakSlot, std::move(onDemand),
                       /*highPriority=*/true);
            },
            slot.get())) {
        pack.NoteGfxSchedRejectPrep();
    }
}
catch (...) {
}

void ScheduleTranslatedGraphicsOverlay0x2B0(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    const void* titlePsoKey) noexcept
try
{
    if (!self || !self->desktop || !self->pipelineRegistry || !titlePsoKey ||
        !AsyncTranslatedPsoEnabled() ||
        pc_compat::translated_gfx::TranslatedGraphicsPolicy::Environment().Mode() ==
            pc_compat::translated_gfx::TranslatedPassPolicy::Disabled) {
        return;
    }
    auto& pack = ObservedTranslatedPack();
    if (!pack.IsLoaded() || stream.SizeInBytes != 0x2B0u || !stream.pPipelineStateSubobjectStream) {
        return;
    }
    const auto* raw = static_cast<const unsigned char*>(stream.pPipelineStateSubobjectStream);
    UINT vsTag = UINT_MAX, psTag = UINT_MAX;
    D3D12_SHADER_BYTECODE vsBc{}, psBc{};
    std::memcpy(&vsTag, raw + 0x10u, sizeof(vsTag));
    std::memcpy(&vsBc, raw + 0x18u, sizeof(vsBc));
    std::memcpy(&psTag, raw + 0x28u, sizeof(psTag));
    std::memcpy(&psBc, raw + 0x30u, sizeof(psBc));
    const bool isMesh = (vsTag == kScarlettGraphicsStreamMeshTag);
    const bool isVs = (vsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS);
    if (isMesh) {
        pack.NoteMsSchedAttempt();
    }
    if ((!isMesh && !isVs) || !vsBc.pShaderBytecode || vsBc.BytecodeLength < 32u) {
        pack.NoteGfxSchedRejectStage();
        return;
    }
    const uint32_t rejectMask = EffectiveTranslatedRejectFeatureMask(self);
    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
    const auto* primaryEntry = pack.FindMatchingEntry(
        isMesh ? pc_compat::translated_shader_cache::Stage::Mesh
               : pc_compat::translated_shader_cache::Stage::Vertex,
        vsBc,
        rejectMask,
        &audit);
    if (psBc.BytecodeLength != 0u &&
        (psTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
         !psBc.pShaderBytecode || psBc.BytecodeLength < 32u)) {
        pack.NoteGfxSchedRejectStage();
        return;
    }
    const bool hasPs = (psTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS &&
                        psBc.pShaderBytecode != nullptr && psBc.BytecodeLength >= 32u);
    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
    if (!primaryEntry) {
        const bool linked = isMesh && !audit.foundInPack && pack.FindLinkedMeshPair(
            vsBc, hasPs ? psBc : D3D12_SHADER_BYTECODE{}, rejectMask,
            Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT"), primaryEntry, psEntry);
        if (!linked) {
            TraceTranslatedShaderAudit(isMesh ? "0x2B0-MS" : "0x2B0-VS", audit);
            pack.NoteGfxSchedRejectPackMiss();
            return;
        }
    }
    if (hasPs && !psEntry) {
        psEntry = pack.FindMatchingEntry(
            pc_compat::translated_shader_cache::Stage::Pixel,
            psBc,
            rejectMask,
            &audit);
        if (!psEntry) {
            TraceTranslatedShaderAudit("0x2B0-PS", audit);
            pack.NoteGfxSchedRejectPackMiss();
            return;
        }
    }

    const auto parsed = pc_compat::ParseScarlettGraphicsPipelineStream(stream);
    if (FAILED(parsed.parseStatus)) {
        pack.NoteGfxSchedRejectParse();
        return;
    }
    if (parsed.isAmplificationShader && parsed.graphicsDesc.HS.BytecodeLength != 0u) {
        pack.NoteGfxSchedRejectAs();
        return;
    }
    if (parsed.graphicsDesc.GS.BytecodeLength != 0u || parsed.graphicsDesc.HS.BytecodeLength != 0u ||
        parsed.graphicsDesc.DS.BytecodeLength != 0u || parsed.graphicsDesc.StreamOutput.NumEntries != 0u) {
        pack.NoteGfxSchedRejectStage();
        return;
    }

    ScheduleTranslatedGraphicsOverlayFromEntries(
        self, primaryEntry, psEntry, isMesh, parsed.graphicsDesc, parsed.depthStencil1,
        parsed.depthBoundsTestEnable, titlePsoKey);
}
catch (...) {
}

bool TryExtractDeserializedComputeDxbc(
    const void* desc,
    std::vector<unsigned char>& outDxbc,
    pc_compat::ComputeShaderInspection& outInspection,
    UINT64& outQ1,
    UINT64& outQ2) noexcept
{
    outDxbc.clear();
    outInspection = {};
    outQ1 = 0ull;
    outQ2 = 0ull;
    if (!desc) {
        return false;
    }

    std::array<UINT64, 6> q{};
    size_t readQwords = 0u;
    if (FastSehCopyCurrentProcessMemory(q.data(), desc, sizeof(q))) {
        readQwords = 6u;
    } else if (FastSehCopyCurrentProcessMemory(q.data(), desc, 3u * sizeof(UINT64))) {
        readQwords = 3u;
    } else {
        return false;
    }
    outQ1 = q[1];
    outQ2 = q[2];

    struct CandidateSlice {
        UINT64 ptr;
        UINT64 size;
    };
    std::array<CandidateSlice, 3> candidates{};
    size_t candidateCount = 0u;
    candidates[candidateCount++] = {q[1], q[2]};
    if (readQwords >= 6u) {
        candidates[candidateCount++] = {q[4], q[5]};
    }
    candidates[candidateCount++] = {q[2], q[1]};

    constexpr UINT64 kMinPtr = 0x10000ull;
    constexpr UINT64 kMaxBlobBytes = 16ull * 1024ull * 1024ull;
    constexpr size_t kHeaderScanWindow = 4096u;

    try {
        std::array<unsigned char, kHeaderScanWindow + 32u> probe{};
        for (size_t c = 0u; c < candidateCount; ++c) {
            const UINT64 ptrVal = candidates[c].ptr;
            const UINT64 sizeVal = candidates[c].size;
            if (ptrVal < kMinPtr || sizeVal < 32ull || sizeVal > kMaxBlobBytes) {
                continue;
            }
            const size_t probeLen = static_cast<size_t>((std::min)(
                sizeVal, static_cast<UINT64>(kHeaderScanWindow + 32u)));
            if (!FastSehCopyCurrentProcessMemory(
                    probe.data(), reinterpret_cast<const void*>(static_cast<UINT_PTR>(ptrVal)), probeLen)) {
                continue;
            }
            const size_t maxOff = (std::min)(probeLen - 32u, kHeaderScanWindow);
            for (size_t off = 0u; off <= maxOff; off += 4u) {
                if (std::memcmp(probe.data() + off, "DXBC", 4u) != 0) {
                    continue;
                }
                UINT32 version = 0u;
                UINT32 totalSize = 0u;
                UINT32 chunkCount = 0u;
                std::memcpy(&version, probe.data() + off + 20u, sizeof(version));
                std::memcpy(&totalSize, probe.data() + off + 24u, sizeof(totalSize));
                std::memcpy(&chunkCount, probe.data() + off + 28u, sizeof(chunkCount));
                if (version != 1u || totalSize < 32u ||
                    static_cast<UINT64>(off) + static_cast<UINT64>(totalSize) > sizeVal ||
                    chunkCount == 0u || chunkCount > 64u) {
                    continue;
                }
                std::vector<unsigned char> fullDxbc(totalSize);
                if (off + totalSize <= probeLen) {
                    std::memcpy(fullDxbc.data(), probe.data() + off, totalSize);
                } else if (!FastSehCopyCurrentProcessMemory(
                               fullDxbc.data(),
                               reinterpret_cast<const void*>(static_cast<UINT_PTR>(ptrVal + off)),
                               totalSize)) {
                    continue;
                }
                size_t foundOff = 0u;
                size_t foundSize = 0u;
                pc_compat::ComputeShaderInspection info{};
                if (pc_compat::FindEmbeddedDxbcComputeContainer(fullDxbc, foundOff, foundSize, info) &&
                    foundOff == 0u && foundSize == totalSize) {
                    outDxbc = std::move(fullDxbc);
                    outInspection = std::move(info);
                    return true;
                }
            }
        }
    } catch (...) {
        outDxbc.clear();
        outInspection = {};
    }
    return false;
}

} // namespace

void ScarlettDevice::RegisterComputePipelineObject(
    ScarlettDevice* self,
    void* createdObj,
    ID3D12RootSignature* root,
    bool isMockFallback,
    bool hasSynthesizedRoot,
    const pc_compat::ComputeShaderInspection* inspection,
    UINT creationSlot,
    ID3D12RootSignature* translatedRoot,
    std::shared_ptr<const pc_compat::translated_shader_cache::TranslatedComputePlan> translatedPlan,
    ID3D12PipelineState* nativePipelineOverride) noexcept
{
    if (!self || !self->computeRegistry || !createdObj) {
        return;
    }
    ComPtr<ID3D12PipelineState> pso;
    if (nativePipelineOverride) {
        pso = nativePipelineOverride;
    } else {
        if (FAILED(static_cast<IUnknown*>(createdObj)->QueryInterface(IID_PPV_ARGS(pso.GetAddressOf()))) || !pso) {
            return;
        }
        if (ID3D12PipelineState* unwrapped = UnwrapComputePipelineProxy(pso.Get());
            unwrapped && unwrapped != pso.Get()) {
            pso = unwrapped;
        }
    }
    try {
        auto entry = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry::Entry>();
        entry->pipeline = std::move(pso);
        entry->root = root;
        entry->translatedRoot = translatedRoot;
        entry->translatedPlan = std::move(translatedPlan);
        entry->isMockFallback = isMockFallback;
        entry->hasSynthesizedRoot = hasSynthesizedRoot;
        entry->creationSlot = creationSlot;
        if (inspection) {
            entry->hasHash = inspection->hasHashChunk;
            entry->shaderHash = inspection->shaderHash;
            entry->format = inspection->format;
            entry->disposition = inspection->disposition;
            entry->verifiedKernel = inspection->verifiedKernel;
        }
        self->computeRegistry->Register(createdObj, std::move(entry));
    } catch (const std::bad_alloc&) {
    }
}

ID3D12PipelineState* ScarlettDevice::UnwrapComputePipelineProxy(ID3D12PipelineState* pipeline) noexcept
{
    if (!pipeline) {
        return nullptr;
    }
    void* rawProxy = nullptr;
    if (SUCCEEDED(pipeline->QueryInterface(kScarlettComputePsoProxyIid, &rawProxy)) && rawProxy) {
        auto* proxy = static_cast<AsyncComputePsoIdentity*>(rawProxy);
        ID3D12PipelineState* native = proxy->NativePipeline();
        proxy->Release();
        return native;
    }
    return pipeline;
}

ID3D12PipelineState* ScarlettDevice::TryUnwrapComputePageable(ID3D12Pageable* object) noexcept
{
    if (!object) {
        return nullptr;
    }
    void* rawProxy = nullptr;
    if (SUCCEEDED(object->QueryInterface(kScarlettComputePsoProxyIid, &rawProxy)) && rawProxy) {
        auto* proxy = static_cast<AsyncComputePsoIdentity*>(rawProxy);
        ID3D12PipelineState* native = proxy->NativePipeline();
        proxy->Release();
        return native;
    }
    return nullptr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateComputePipelineState(
    ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID iid, void** out)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC sanitized{};
    const D3D12_COMPUTE_PIPELINE_STATE_DESC* effectiveDesc = desc;
    if (desc) {
        const D3D12_PIPELINE_STATE_FLAGS desktopFlags = TranslateScarlettPipelineStateFlags(desc->Flags);
        if (desktopFlags != desc->Flags) {
            sanitized = *desc;
            sanitized.Flags = desktopFlags;
            effectiveDesc = &sanitized;
        }
    }
    ComPtr<ID3D12PipelineState> nativePso;
    HRESULT hr = CreateWithOomRetry(
        self, "CreateComputePipelineState", _ReturnAddress(),
        [&]() {
            nativePso.Reset();
            return self->desktop->CreateComputePipelineState(
                effectiveDesc, IID_PPV_ARGS(nativePso.GetAddressOf()));
        });
    if (SUCCEEDED(hr) && nativePso) {
        hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out);
    } else if (out) {
        *out = nullptr;
    }
    if (SUCCEEDED(hr) && out && *out) {
        pc_compat::ComputeShaderInspection inspection{};
        if (desc && desc->CS.pShaderBytecode && desc->CS.BytecodeLength) {
            inspection = pc_compat::InspectComputeShader(desc->CS);
        }
        RegisterComputePipelineObject(
            self, *out, desc ? desc->pRootSignature : nullptr, false, false, &inspection, 0x58u,
            nullptr, {}, nativePso.Get());
        static std::atomic<UINT> s_create58Traces{0};
        const UINT seq = s_create58Traces.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (seq <= 256u && pc_compat::TraceEnabled()) {
            char hashHex[33]{};
            FormatComputeHashHex(inspection.hasHashChunk, inspection.shaderHash, hashHex);
            pc_compat::Trace(
                "[pc_compat] Scarlett compute pipeline 0x58 pso=%p root=%p size=%zu fmt=%u hash=%s -> 0x%08lX",
                *out, desc ? desc->pRootSignature : nullptr,
                desc ? desc->CS.BytecodeLength : 0u,
                static_cast<UINT>(inspection.format), hashHex, static_cast<DWORD>(hr));
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateComputePipelineStateX(
    ScarlettDevice* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
    UINT64 option1, UINT64 option2, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !desc->CS.pShaderBytecode || !desc->CS.BytecodeLength) {
        return E_INVALIDARG;
    }
    if (option1 || option2) {
        return E_NOTIMPL;
    }
    void* const callerAddr = _ReturnAddress();
    const uint64_t callerRva = static_cast<uint64_t>(ResolveCallerRva(callerAddr));
    const bool mockEnabled = ScarlettGraphicsMockEnabled();
    const bool computeTranslationEnabled = Enabled(L"PC_COMPAT_D3D12_COMPUTE_TRANSLATION");
    const bool translatedPackLoaded = ObservedTranslatedPack().IsLoaded();
    if (computeTranslationEnabled || !mockEnabled || translatedPackLoaded) {
        if (translatedPackLoaded) {
            const HRESULT asyncHr = TryCreateAsyncTranslatedCompute(self, *desc, 0x1F0u, iid, out);
            if (asyncHr != S_FALSE) {
                return asyncHr;
            }
        }
        pc_compat::ComputeTranslationOptions options{};
        std::shared_ptr<const RootSigFastRecord> fastRootStorage;
        std::vector<uint8_t> rootBlobStorage;
        std::array<uint8_t, 32> rootSha256Storage{};
        PopulateComputeTranslationOptions(
            self, desc->pRootSignature, desc->CS, callerRva,
            false, mockEnabled, options, fastRootStorage, rootBlobStorage, rootSha256Storage);
        pc_compat::ComputeTranslationResult tr{};
        ComPtr<ID3D12PipelineState> nativePso;
        HRESULT hr = CreateWithOomRetry(
            self, "CreateComputePipelineStateX(translated)", callerAddr,
            [&]() {
                nativePso.Reset();
                tr = {};
                return pc_compat::CreateTranslatedComputePipelineState(
                    self->desktop.Get(), *desc, options, IID_PPV_ARGS(nativePso.GetAddressOf()), &tr);
            });
        bool usedMockFallback = false;
        if (FAILED(hr) && mockEnabled && desc->pRootSignature) {
            hr = CreateWithOomRetry(
                self, "CreateComputePipelineStateX(mock)", callerAddr,
                [&]() {
                    nativePso.Reset();
                    return pc_compat::CreateGenericComputeReplacement(
                        self->desktop.Get(), *desc, IID_PPV_ARGS(nativePso.GetAddressOf()));
                });
            usedMockFallback = SUCCEEDED(hr);
        }
        if (SUCCEEDED(hr) && nativePso) {
            hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out);
        }
        if (SUCCEEDED(hr) && *out) {
            RegisterComputePipelineObject(
                self, *out, desc->pRootSignature, usedMockFallback,
                tr.synthesizedRootSignature, &tr.inspection, 0x1F0u,
                tr.translatedRootSignature.Get(), tr.translatedComputePlan, nativePso.Get());
        }
        if (translatedPackLoaded) {
            static std::atomic<uint64_t> packHits{0};
            static std::atomic<uint64_t> packFallbacks{0};
            TraceTranslatedPack("0x1F0", tr.usedTranslatedShaderCache ? "hit" : "fallback",
                hr, tr.usedTranslatedShaderCache ? packHits : packFallbacks);
        }
        if (pc_compat::TraceEnabled()) {
            char hashHex[33]{};
            FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
            pc_compat::Trace(
                "[pc_compat] Scarlett compute translation pso=%p root=%p size=%zu fmt=%u disp=%u "
                "repl=%u mock=%u rs=%u rsBlob=%zu hash=%s -> 0x%08lX",
                *out, desc->pRootSignature,
                desc->CS.BytecodeLength,
                static_cast<UINT>(tr.inspection.format),
                static_cast<UINT>(tr.inspection.disposition),
                tr.usedReplacement ? 1u : 0u,
                usedMockFallback ? 1u : 0u,
                tr.synthesizedRootSignature ? 1u : 0u,
                options.serializedRootSignatureSize,
                hashHex,
                static_cast<DWORD>(hr));
        }
        return hr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC sanitizedDesktopDesc = *desc;
    sanitizedDesktopDesc.Flags = TranslateScarlettPipelineStateFlags(desc->Flags);
    ComPtr<ID3D12PipelineState> nativePso;
    HRESULT hr = CreateWithOomRetry(
        self, "CreateComputePipelineStateX(desktop)", callerAddr,
        [&]() {
            nativePso.Reset();
            return self->desktop->CreateComputePipelineState(
                &sanitizedDesktopDesc, IID_PPV_ARGS(nativePso.GetAddressOf()));
        });
    if (SUCCEEDED(hr) && nativePso) {
        hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out);
    }
    const pc_compat::ComputeShaderInspection inspection = pc_compat::InspectComputeShader(desc->CS);
    if (SUCCEEDED(hr) && *out) {
        RegisterComputePipelineObject(
            self, *out, desc->pRootSignature, false, false, &inspection, 0x1F0u,
            nullptr, {}, nativePso.Get());
    }
    const char* bytecode = static_cast<const char*>(desc->CS.pShaderBytecode);
    const int headerSize = static_cast<int>((std::min)(desc->CS.BytecodeLength, SIZE_T{4}));
    pc_compat::Trace("[pc_compat] Scarlett compute pipeline pso=%p root=%p size=%zu header=%.*s -> 0x%08lX",
                     *out, desc->pRootSignature, desc->CS.BytecodeLength, headerSize, bytecode,
                     static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::DeserializeComputePipelineStateX(
    ScarlettDevice* self, ID3D12RootSignature* const* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || !*desc) {
        return E_INVALIDARG;
    }
    const bool computeExtendedEnabled = pc_compat::scarlett_compute::ComputeExtendedEnabled();
    const bool translatedPackLoaded = ObservedTranslatedPack().IsLoaded();
    void* const callerAddr = _ReturnAddress();
    const uint64_t callerRva = static_cast<uint64_t>(ResolveCallerRva(callerAddr));
    UINT64 probedQ1 = 0ull;
    UINT64 probedQ2 = 0ull;
    if (computeExtendedEnabled || translatedPackLoaded) {
        std::vector<unsigned char> extractedDxbc;
        pc_compat::ComputeShaderInspection extractedInfo{};
        if (TryExtractDeserializedComputeDxbc(desc, extractedDxbc, extractedInfo, probedQ1, probedQ2)) {
            const bool desktopPassthrough =
                extractedInfo.disposition == pc_compat::ComputeTranslationDisposition::NativeDesktopPassthrough;
            if (desktopPassthrough || translatedPackLoaded) {
                D3D12_COMPUTE_PIPELINE_STATE_DESC translatedDesc{};
                translatedDesc.pRootSignature = *desc;
                translatedDesc.CS = {extractedDxbc.data(), extractedDxbc.size()};
                if (!desktopPassthrough && translatedPackLoaded &&
                    pc_compat::translated_shader_cache::LazyTranslatedPsoEnabled()) {
                    const HRESULT asyncHr =
                        TryCreateAsyncTranslatedCompute(self, translatedDesc, 0x218u, iid, out);
                    if (asyncHr != S_FALSE) {
                        return asyncHr;
                    }
                }
                pc_compat::ComputeTranslationOptions options{};
                std::shared_ptr<const RootSigFastRecord> fastRootStorage;
                std::vector<uint8_t> rootBlobStorage;
                std::array<uint8_t, 32> rootSha256Storage{};
                PopulateComputeTranslationOptions(
                    self, *desc, translatedDesc.CS, callerRva,
                    false, false, options, fastRootStorage, rootBlobStorage, rootSha256Storage);
                pc_compat::ComputeTranslationResult tr{};
                ComPtr<ID3D12PipelineState> nativePso;
                HRESULT trHr = CreateWithOomRetry(
                    self, "DeserializeComputePipelineStateX(translated)", callerAddr,
                    [&]() {
                        nativePso.Reset();
                        tr = {};
                        return pc_compat::CreateTranslatedComputePipelineState(
                            self->desktop.Get(), translatedDesc, options,
                            IID_PPV_ARGS(nativePso.GetAddressOf()), &tr);
                    });
                if (SUCCEEDED(trHr) && nativePso) {
                    trHr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out);
                }
                if (SUCCEEDED(trHr) && *out) {
                    RegisterComputePipelineObject(
                        self, *out, *desc, false, tr.synthesizedRootSignature, &tr.inspection, 0x218u,
                        tr.translatedRootSignature.Get(), tr.translatedComputePlan, nativePso.Get());
                    if (translatedPackLoaded) {
                        static std::atomic<uint64_t> packHits{0};
                        static std::atomic<uint64_t> packFallbacks{0};
                        TraceTranslatedPack("0x218", tr.usedTranslatedShaderCache ? "hit" : "replacement",
                            trHr, tr.usedTranslatedShaderCache ? packHits : packFallbacks);
                    }
                    static std::atomic<UINT> s_deser218CatalogHits{0};
                    const UINT hitSeq = s_deser218CatalogHits.fetch_add(1u, std::memory_order_relaxed) + 1u;
                    if (hitSeq <= 256u && pc_compat::TraceEnabled()) {
                        char hashHex[33]{};
                        FormatComputeHashHex(tr.inspection.hasHashChunk, tr.inspection.shaderHash, hashHex);
                        pc_compat::Trace(
                            "[pc_compat] Scarlett compute deserialize 0x218 pso=%p root=%p mock=0 repl=%u "
                            "hash=%s -> 0x%08lX (hit=%u)",
                            *out, *desc, tr.usedReplacement ? 1u : 0u,
                            hashHex,
                            static_cast<DWORD>(trHr), hitSeq);
                    }
                    return trHr;
                }
            }
        }
    }
    if (ShouldDeclineComputeCache218(translatedPackLoaded, callerRva)) {
        static std::atomic<uint64_t> packDeclines{0};
        TraceTranslatedPack("0x218", "retry-0x1F0", DXGI_ERROR_UNSUPPORTED, packDeclines);
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!ScarlettGraphicsMockEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    ID3D12RootSignature* rootSig = *desc;
    HRESULT hr = E_FAIL;
    if (DeviceFastState* fast = GetOrCreateDeviceFastState(self)) {
        std::shared_ptr<GenericComputePsoSlot> slot;
        {
            std::shared_lock<std::shared_mutex> lock(fast->genericComputeMutex);
            const auto it = fast->genericComputePsoCache.find(rootSig);
            if (it != fast->genericComputePsoCache.end()) {
                slot = it->second;
            }
        }
        if (!slot) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC native{};
            native.pRootSignature = rootSig;
            ComPtr<ID3D12PipelineState> createdPso;
            hr = CreateWithOomRetry(
                self, "DeserializeComputePipelineStateX(generic_cached)", callerAddr,
                [&]() {
                    createdPso.Reset();
                    return pc_compat::CreateGenericComputeReplacement(
                        self->desktop.Get(), native, IID_PPV_ARGS(createdPso.GetAddressOf()));
                });
            if (SUCCEEDED(hr) && createdPso) {
                try {
                    auto candidate = std::make_shared<GenericComputePsoSlot>();
                    candidate->pipeline = std::move(createdPso);
                    bool inserted = false;
                    {
                        std::unique_lock<std::shared_mutex> lock(fast->genericComputeMutex);
                        if (fast->genericComputePsoCache.size() >= DeviceFastState::kMaxGenericComputeEntries) {
                            fast->genericComputePsoCache.clear();
                        }
                        auto [it, didInsert] = fast->genericComputePsoCache.try_emplace(rootSig, candidate);
                        slot = it->second;
                        inserted = didInsert;
                    }
                    if (inserted) {
                        std::weak_ptr<DeviceFastState> weakFast = fast->weak_from_this();
                        auto* sentinel = new (std::nothrow) DeviceFastRootSigSentinel(
                            std::move(weakFast), rootSig, rootSig, true);
                        if (sentinel) {
                            (void)rootSig->SetPrivateDataInterface(kDeviceFastComputePsoSentinelGuid, sentinel);
                            sentinel->Release();
                        }
                    }
                } catch (...) {
                    slot.reset();
                    hr = E_OUTOFMEMORY;
                }
            }
        }
        if (slot && slot->pipeline) {
            hr = WrapNativeComputePipelineForTitle(slot->pipeline.Get(), iid, out);
            if (SUCCEEDED(hr) && *out) {
                RegisterComputePipelineObject(
                    self, *out, rootSig, true, false, nullptr, 0x218u,
                    nullptr, {}, slot->pipeline.Get());
            }
        }
    } else {
        D3D12_COMPUTE_PIPELINE_STATE_DESC native{};
        native.pRootSignature = rootSig;
        ComPtr<ID3D12PipelineState> nativePso;
        hr = CreateWithOomRetry(
            self, "DeserializeComputePipelineStateX(generic)", callerAddr,
            [&]() {
                nativePso.Reset();
                return pc_compat::CreateGenericComputeReplacement(
                    self->desktop.Get(), native, IID_PPV_ARGS(nativePso.GetAddressOf()));
            });
        if (SUCCEEDED(hr) && nativePso) {
            hr = WrapNativeComputePipelineForTitle(nativePso.Get(), iid, out);
        }
        if (SUCCEEDED(hr) && *out) {
            RegisterComputePipelineObject(
                self, *out, rootSig, true, false, nullptr, 0x218u,
                nullptr, {}, nativePso.Get());
        }
    }
    static std::atomic<UINT> s_deser218Traces{0};
    const UINT seq = s_deser218Traces.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (seq <= 16u && pc_compat::TraceEnabled()) {
        pc_compat::Trace("[pc_compat] Scarlett compute deserialize 0x218 pso=%p root=%p mock=1 q1=0x%llX q2=0x%llX -> 0x%08lX",
                         *out, *desc, static_cast<unsigned long long>(probedQ1),
                         static_cast<unsigned long long>(probedQ2), static_cast<DWORD>(hr));
    } else if (seq <= 256u && pc_compat::TraceEnabled()) {
        pc_compat::Trace("[pc_compat] Scarlett compute deserialize 0x218 pso=%p root=%p mock=1 -> 0x%08lX",
                         *out, *desc, static_cast<DWORD>(hr));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::SetFrameIntervalX(ScarlettDevice* self, IDXGIOutput* output,
                                                            UINT intervalUs, UINT period, UINT flags)
{
    const HRESULT hr = self->frameTiming.SetFrameIntervalX(output, intervalUs, period, flags);
    pc_compat::Trace("[pc_compat] Scarlett SetFrameIntervalX intervalUs=%u period=%u flags=%u -> 0x%08lX",
                     intervalUs, period, flags, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::ScheduleFrameEventX(ScarlettDevice* self, UINT event, UINT offsetUs,
                                                              const void* parameters, UINT flags)
{
    const HRESULT hr = self->frameTiming.ScheduleFrameEventX(event, offsetUs, parameters, flags);
    pc_compat::Trace("[pc_compat] Scarlett ScheduleFrameEventX event=%u offsetUs=%u flags=%u -> 0x%08lX",
                     event, offsetUs, flags, static_cast<DWORD>(hr));
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateCommandSignature(
    ScarlettDevice* self, const D3D12_COMMAND_SIGNATURE_DESC* desc, ID3D12RootSignature* root,
    REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc || (desc->NumArgumentDescs && !desc->pArgumentDescs)) {
        return E_INVALIDARG;
    }
    D3D12_COMMAND_SIGNATURE_DESC native = *desc;
    std::vector<D3D12_INDIRECT_ARGUMENT_DESC> translatedArgs;
    D3D12_INDIRECT_ARGUMENT_DESC inlineArgs[8]{};
    bool hasXboxExtendedArg = false;
    bool hasXboxExtendedDispatch = false;
    bool hasXboxExtendedDispatchMesh = false;
    UINT nonPaddingCount = 0u;
    bool hasRootArgChanges = false;
    if (desc->NumArgumentDescs > 0u && desc->pArgumentDescs) {
        for (UINT i = 0u; i < desc->NumArgumentDescs; ++i) {
            const UINT argType = static_cast<UINT>(desc->pArgumentDescs[i].Type);
            if (argType == 0x68u || argType == 0x69u) {
                hasXboxExtendedArg = true;
                hasXboxExtendedDispatch = true;
                ++nonPaddingCount;
            } else if (argType == 0x6Bu) {
                hasXboxExtendedArg = true;
                hasXboxExtendedDispatchMesh = true;
                ++nonPaddingCount;
            } else if (argType == 0x64u) {
                hasXboxExtendedArg = true;
            } else {
                ++nonPaddingCount;
                if (argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW) ||
                    argType == static_cast<UINT>(D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT)) {
                    hasRootArgChanges = true;
                }
            }
        }
    }
    const UINT type = desc->NumArgumentDescs > 0u && desc->pArgumentDescs
        ? static_cast<UINT>(desc->pArgumentDescs[desc->NumArgumentDescs - 1u].Type)
        : UINT_MAX;
    // Translate Xbox extended indirect arguments (GDKX 261000 gen9/d3d12_xs.h:17220-17231):
    //   0x64 (PADDING)         -> omit from Desktop arg list while keeping ByteStride
    //   0x68 (DISPATCHX)       -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
    //   0x69 (DISPATCH_L2/SGL) -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
    //   0x6B (DISPATCH_MESH_X) -> D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH
    const bool dispatchStrideOk = !hasXboxExtendedDispatch ||
                                  native.ByteStride >= sizeof(D3D12_DISPATCH_ARGUMENTS);
    const bool meshStrideOk = !hasXboxExtendedDispatchMesh ||
                              native.ByteStride >= pc_compat::ScarlettIndirectClampPass::kXboxMeshXArgumentBytes;
    if (hasXboxExtendedArg && nonPaddingCount > 0u && dispatchStrideOk && meshStrideOk) {
        D3D12_INDIRECT_ARGUMENT_DESC* dstArgs = nullptr;
        if (nonPaddingCount <= ARRAYSIZE(inlineArgs)) {
            dstArgs = inlineArgs;
        } else {
            try {
                translatedArgs.resize(nonPaddingCount);
                dstArgs = translatedArgs.data();
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
        UINT outIdx = 0u;
        for (UINT i = 0u; i < desc->NumArgumentDescs; ++i) {
            const UINT argType = static_cast<UINT>(desc->pArgumentDescs[i].Type);
            if (argType == 0x64u) {
                continue;
            }
            if (argType == 0x68u || argType == 0x69u) {
                dstArgs[outIdx] = {};
                dstArgs[outIdx].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            } else if (argType == 0x6Bu) {
                dstArgs[outIdx] = {};
                dstArgs[outIdx].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
            } else {
                dstArgs[outIdx] = desc->pArgumentDescs[i];
            }
            ++outIdx;
        }
        native.NumArgumentDescs = outIdx;
        native.pArgumentDescs = dstArgs;
    }
    ID3D12RootSignature* effectiveRoot =
        (ScarlettGraphicsMockEnabled() && !hasRootArgChanges) ? nullptr : root;
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateCommandSignature", _ReturnAddress(),
        [&]() {
            *out = nullptr;
            return self->desktop->CreateCommandSignature(&native, effectiveRoot, iid, out);
        });
    if (SUCCEEDED(hr) && *out) {
        RegisterCommandSignatureMeta(*out, *desc);
    }
    static std::atomic<uint64_t> s_cmdSigTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_cmdSigTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett command signature type=0x%X stride=%u -> 0x%08lX",
                         type, desc->ByteStride, static_cast<DWORD>(hr));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::WaitFrameEventX(ScarlettDevice* self, UINT event, UINT timeoutMs,
                                                          const void* parameters, UINT flags, UINT64* token)
{
    const HRESULT hr = self->frameTiming.WaitFrameEventX(event, timeoutMs, parameters, flags, token);
    static std::atomic<uint64_t> s_waitFrameTrace{0};
    if (pc_compat::ShouldSampleHotTrace(s_waitFrameTrace, FAILED(hr))) {
        pc_compat::Trace("[pc_compat] Scarlett WaitFrameEventX event=%u timeout=%u flags=%u -> 0x%08lX",
                         event, timeoutMs, flags, static_cast<DWORD>(hr));
    }
    return hr;
}

// Scarlett device slot 0x288 (game_scarlett_master.exe+0x2482710):
// HRESULT(self, UINT64 frameToken, UINT mask, UINT* pInOutCount, ScarlettFrameEventRecord* pOutEvents)
HRESULT STDMETHODCALLTYPE ScarlettDevice::GetFrameEventsX(ScarlettDevice* self, UINT64 frameToken, UINT eventMask,
                                                          UINT* pInOutCount,
                                                          pc_compat::ScarlettFrameEventRecord* pOutEvents)
{
    if (!ScarlettGraphicsMockEnabled()) {
        return E_NOTIMPL;
    }
    if (!pInOutCount) {
        static std::atomic<UINT> nullCountTraces{0};
        const UINT sample = nullCountTraces.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 4u) {
            pc_compat::Trace("[pc_compat] Scarlett GetFrameEventsX 0x288 token=%llu mask=0x%X "
                             "countPtr=null -> 0x80070057 (sample %u/4)",
                             static_cast<unsigned long long>(frameToken), eventMask, sample);
        }
        return E_INVALIDARG;
    }
    const UINT inCount = *pInOutCount;
    if (inCount > 0u && !pOutEvents) {
        static std::atomic<UINT> nullOutTraces{0};
        const UINT sample = nullOutTraces.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 4u) {
            pc_compat::Trace("[pc_compat] Scarlett GetFrameEventsX 0x288 token=%llu mask=0x%X "
                             "inCount=%u out=null -> 0x80070057 (sample %u/4)",
                             static_cast<unsigned long long>(frameToken), eventMask, inCount, sample);
        }
        return E_INVALIDARG;
    }
    const HRESULT hr = self->frameTiming.GetFrameEventsX(
        frameToken, eventMask, pInOutCount, pOutEvents, /*allowDiagnosticFallback=*/true);
    static std::atomic<UINT> callTraces{0};
    const UINT sample = callTraces.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (sample <= 4u) {
        pc_compat::Trace("[pc_compat] Scarlett GetFrameEventsX 0x288 token=%llu mask=0x%X "
                         "inCount=%u outCount=%u -> 0x%08lX (sample %u/4)",
                         static_cast<unsigned long long>(frameToken), eventMask, inCount,
                         *pInOutCount, static_cast<DWORD>(hr), sample);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateRootSignature(
    ScarlettDevice* self, UINT nodeMask, const void* blob, SIZE_T blobBytes, REFIID iid, void** out)
{
    const HRESULT hr = CreateWithOomRetry(
        self, "CreateRootSignature", _ReturnAddress(),
        [&]() {
            if (out) {
                *out = nullptr;
            }
            return self->desktop->CreateRootSignature(nodeMask, blob, blobBytes, iid, out);
        });
    if (SUCCEEDED(hr) && out && *out && blob && blobBytes > 0u) {
        ComPtr<ID3D12RootSignature> rs;
        if (SUCCEEDED(static_cast<IUnknown*>(*out)->QueryInterface(IID_PPV_ARGS(rs.GetAddressOf())))) {
            StoreRootSignatureFastRecord(self, rs.Get(), blob, blobBytes);
            if (self->rootSignatureCatalog) {
                self->rootSignatureCatalog->Register(
                    rs.Get(), blob, blobBytes,
                    Runtime().createVersionedRootSignatureDeserializer,
                    Runtime().createRootSignatureDeserializer);
            }
        }
    }
    return hr;
}

// 0x247A5C2 passes the cache's base PSO and a span of 0x14C-byte
// graphics state overrides. Returning an empty output is a cache miss:
// 0x24799D2 then selects complete stream construction at 0x24799DB.
HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateDerivedGraphicsPipelineX(
    ScarlettDevice* self, const void* base, UINT count, const void* overrides, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return E_NOINTERFACE;
    }
    if (!base || (count != 0 && !overrides)) {
        return E_INVALIDARG;
    }
    // The cached 0x1C8 output has no usable Desktop creation recipe.
    // Decline derivation and let the title supply the original full stream.
    if (self->diagnosticPsoTrace) {
        self->diagnosticPsoTrace->RecordDerive1B8(DXGI_ERROR_UNSUPPORTED, count);
    } else {
        pc_compat::Trace("[pc_compat] Scarlett graphics derive 0x1B8 base=%p count=%u full-stream fallback -> 0x%08lX",
                         base, count, static_cast<DWORD>(DXGI_ERROR_UNSUPPORTED));
    }
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT ScarlettDevice::CreateNativeGraphicsStream(ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream, REFIID iid, void** out)
{
    const auto parsed = pc_compat::ParseScarlettGraphicsPipelineStream(stream);
    if (FAILED(parsed.parseStatus)) {
        return parsed.parseStatus;
    }
    auto desc = parsed.graphicsDesc;
    TranslateScarlettGraphicsPsoFormats(self, desc);
    desc.Flags = TranslateScarlettPipelineStateFlags(desc.Flags);
    desc.PrimitiveTopologyType =
        pc_compat::translated_shader_cache::detail::SanitizeGraphicsPrimitiveTopologyType(
            desc.PrimitiveTopologyType);
    if (!desc.pRootSignature || !desc.VS.pShaderBytecode || desc.VS.BytecodeLength == 0 ||
        ((desc.PS.pShaderBytecode != nullptr) != (desc.PS.BytecodeLength != 0))) {
        return E_INVALIDARG;
    }
    using pc_compat::BytecodeContainerKind;
    const auto desktop = [](BytecodeContainerKind kind) {
        return kind == BytecodeContainerKind::Dxbc || kind == BytecodeContainerKind::Dxil;
    };
    const bool supportedState = !parsed.hasUnsupportedStages && !parsed.depthBoundsTestEnable;
    bool validVs = desktop(parsed.vsInfo.container);
    bool validPs = parsed.psInfo.container == BytecodeContainerKind::Empty || desktop(parsed.psInfo.container);
    HRESULT hr = DXGI_ERROR_UNSUPPORTED;
    if (supportedState && validVs && validPs) {
        ComPtr<ID3D12PipelineState> native;
        hr = CreateWithOomRetry(
            self, "CreateNativeGraphicsStream", _ReturnAddress(),
            [&]() {
                native.Reset();
                if (!self->pipelineRegistry && out) {
                    *out = nullptr;
                }
                return self->desktop->CreateGraphicsPipelineState(&desc, iid,
                    self->pipelineRegistry ? reinterpret_cast<void**>(native.GetAddressOf()) : out);
            });
        if (SUCCEEDED(hr) && self->pipelineRegistry) {
            const uint8_t psoRenderFlags = ComputeScarlettPsoRenderFlags(desc);
            hr = pipeline_binding::GraphicsPipelineView::Create(*self->pipelineRegistry, native.Get(),
                desc.pRootSignature, desc.pRootSignature, iid, out, false, psoRenderFlags);
        }
    }
    pc_compat::Trace("[pc_compat] Scarlett full graphics 0x2B0 native root=%p VS=%u PS=%u pso=%p -> 0x%08lX",
                     desc.pRootSignature, static_cast<UINT>(parsed.vsInfo.container),
                     static_cast<UINT>(parsed.psInfo.container), *out, static_cast<DWORD>(hr));
    return hr;
}

namespace {

static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS) == 0x18u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) == 0x19u);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) == 0x1Au);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) == 0x1Bu);
static_assert(static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2) == 0x1Cu);

struct TranslatedScarlettSubobjectStream {
    std::vector<uint8_t> desktopBytes;
    ID3D12RootSignature* rootSignature = nullptr;
    D3D12_SHADER_BYTECODE primaryShader{};
    D3D12_SHADER_BYTECODE ps{};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC graphicsDesc{};
    D3D12_DEPTH_STENCIL_DESC1 depthStencil1{};
    DXGI_FORMAT rtvFormats[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    UINT numRenderTargets = 0u;
    DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT originalDsvFormat = DXGI_FORMAT_UNKNOWN;
    uint8_t renderFlags = 0u;
    bool hasPrimaryShader = false;
    bool isMesh = false;
    bool hasAmplificationShader = false;
    bool hasUnsupportedStages = false;
    bool depthBoundsTestEnable = false;
    bool hasComputeShader = false;
    bool hasAnyShader = false;
    bool allShadersDesktopBytecode = true;
};

bool IsDesktopDxbcOrDxilBytecode(const D3D12_SHADER_BYTECODE& bc) noexcept
{
    if (!bc.pShaderBytecode || bc.BytecodeLength == 0u) {
        return true;
    }
    if (bc.BytecodeLength < 4u) {
        return false;
    }
    char magic[4]{};
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(magic, bc.pShaderBytecode, sizeof(magic))) {
        return false;
    }
    return magic[0] == 'D' && magic[1] == 'X' && magic[2] == 'B' && magic[3] == 'C';
}

bool TranslateScarlettPipelineStateStream(
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    TranslatedScarlettSubobjectStream& out) noexcept
{
    out = {};
    out.graphicsDesc.SampleMask = UINT_MAX;
    out.graphicsDesc.SampleDesc = {1u, 0u};
    out.graphicsDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    out.graphicsDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    out.graphicsDesc.RasterizerState.DepthClipEnable = TRUE;
    out.graphicsDesc.DepthStencilState.DepthEnable = FALSE;
    out.graphicsDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    out.graphicsDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    out.graphicsDesc.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    out.graphicsDesc.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    out.graphicsDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    for (auto& rt : out.graphicsDesc.BlendState.RenderTarget) {
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    constexpr SIZE_T kMaxStreamBytes = 64u * 1024u;
    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes < sizeof(UINT) ||
        stream.SizeInBytes > kMaxStreamBytes) {
        return false;
    }
    std::vector<uint8_t> srcBytes;
    try {
        srcBytes.resize(stream.SizeInBytes);
        out.desktopBytes.reserve(stream.SizeInBytes);
    } catch (...) {
        return false;
    }
    if (!pc_compat::detail::SehCopyCurrentProcessMemory(
            srcBytes.data(), stream.pPipelineStateSubobjectStream, stream.SizeInBytes)) {
        return false;
    }

    const auto alignUp = [](size_t v, size_t a) noexcept -> size_t {
        return (v + (a - 1u)) & ~(a - 1u);
    };
    const auto appendDesktop = [&](UINT desktopTag, const void* payload, size_t payloadSize, size_t payloadAlign) noexcept -> bool {
        const size_t base = out.desktopBytes.size();
        const size_t payloadOff = alignUp(sizeof(UINT), payloadAlign);
        const size_t totalSize = alignUp(payloadOff + payloadSize, sizeof(void*));
        try {
            out.desktopBytes.resize(base + totalSize, 0u);
        } catch (...) {
            return false;
        }
        std::memcpy(out.desktopBytes.data() + base, &desktopTag, sizeof(desktopTag));
        std::memcpy(out.desktopBytes.data() + base + payloadOff, payload, payloadSize);
        return true;
    };

    size_t offset = 0u;
    while (offset < srcBytes.size()) {
        if (offset + sizeof(UINT) > srcBytes.size()) {
            return false;
        }
        UINT rawTag = UINT_MAX;
        std::memcpy(&rawTag, srcBytes.data() + offset, sizeof(rawTag));

        size_t payloadAlign = 4u;
        size_t payloadSize = 0u;
        UINT desktopTag = rawTag;
        bool skipSubobject = false;

        switch (rawTag) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
            payloadAlign = alignof(ID3D12RootSignature*);
            payloadSize = sizeof(ID3D12RootSignature*);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
            payloadAlign = alignof(D3D12_STREAM_OUTPUT_DESC);
            payloadSize = sizeof(D3D12_STREAM_OUTPUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
            payloadAlign = alignof(D3D12_BLEND_DESC);
            payloadSize = sizeof(D3D12_BLEND_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
            payloadAlign = alignof(UINT);
            payloadSize = sizeof(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
            payloadAlign = alignof(D3D12_RASTERIZER_DESC);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
            payloadAlign = alignof(D3D12_INPUT_LAYOUT_DESC);
            payloadSize = sizeof(D3D12_INPUT_LAYOUT_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
            payloadAlign = alignof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            payloadSize = sizeof(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
            payloadAlign = alignof(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            payloadSize = sizeof(D3D12_PRIMITIVE_TOPOLOGY_TYPE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
            payloadAlign = alignof(D3D12_RT_FORMAT_ARRAY);
            payloadSize = sizeof(D3D12_RT_FORMAT_ARRAY);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
            payloadAlign = alignof(DXGI_FORMAT);
            payloadSize = sizeof(DXGI_FORMAT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
            payloadAlign = alignof(DXGI_SAMPLE_DESC);
            payloadSize = sizeof(DXGI_SAMPLE_DESC);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
            payloadAlign = alignof(UINT);
            payloadSize = sizeof(UINT);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
            payloadAlign = alignof(D3D12_CACHED_PIPELINE_STATE);
            payloadSize = sizeof(D3D12_CACHED_PIPELINE_STATE);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            payloadAlign = alignof(D3D12_PIPELINE_STATE_FLAGS);
            payloadSize = sizeof(D3D12_PIPELINE_STATE_FLAGS);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC1);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC1);
            break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
            payloadAlign = alignof(D3D12_VIEW_INSTANCING_DESC);
            payloadSize = sizeof(D3D12_VIEW_INSTANCING_DESC);
            break;
        // GDKX 261000 gen9/d3d12_xs.h:14222-14237 Xbox-shifted & Xbox-only subobjects:
        case 0x17u: // Xbox AS (23) -> Desktop AS (24 / 0x18)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS);
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case 0x18u: // Xbox MS (24) -> Desktop MS (25 / 0x19)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS);
            payloadAlign = alignof(D3D12_SHADER_BYTECODE);
            payloadSize = sizeof(D3D12_SHADER_BYTECODE);
            break;
        case 0x19u: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_PIXEL_SHADER_OPTIONS (8x enum = 32B)
            payloadAlign = 4u;
            payloadSize = 32u;
            skipSubobject = true;
            break;
        case 0x1Au: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_OPTIONS (4 BOOL + 6 UINT8 + 2B pad = 24B)
            payloadAlign = 4u;
            payloadSize = 24u;
            skipSubobject = true;
            break;
        case 0x1Bu: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_GRAPHICS_SHADER_LIMITS (15 UINT = 60B)
            payloadAlign = 4u;
            payloadSize = 60u;
            skipSubobject = true;
            break;
        case 0x1Cu: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_TESSELLATION_PARAMETERS (3x 4B = 12B)
            payloadAlign = 4u;
            payloadSize = 12u;
            skipSubobject = true;
            break;
        case 0x1Du: // D3D12XBOX_PIPELINE_STATE_SUBOBJECT_TYPE_COMPUTE_SHADER_LIMITS (6x 4B = 24B)
            payloadAlign = 4u;
            payloadSize = 24u;
            skipSubobject = true;
            break;
        case 0x64u: // Xbox DEPTH_STENCIL2 (100) -> Desktop DEPTH_STENCIL2 (26 / 0x1A)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2);
            payloadAlign = alignof(D3D12_DEPTH_STENCIL_DESC2);
            payloadSize = sizeof(D3D12_DEPTH_STENCIL_DESC2);
            break;
        case 0x65u: // Xbox RASTERIZER1 (101) -> Desktop RASTERIZER1 (27 / 0x1B)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1);
            payloadAlign = alignof(D3D12_RASTERIZER_DESC1);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC1);
            break;
        case 0x66u: // Xbox RASTERIZER2 (102) -> Desktop RASTERIZER2 (28 / 0x1C)
            desktopTag = static_cast<UINT>(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2);
            payloadAlign = alignof(D3D12_RASTERIZER_DESC2);
            payloadSize = sizeof(D3D12_RASTERIZER_DESC2);
            break;
        default:
            return false;
        }

        const size_t payloadOff = offset + alignUp(sizeof(UINT), payloadAlign);
        if (payloadOff + payloadSize > srcBytes.size()) {
            return false;
        }
        const uint8_t* const payloadPtr = srcBytes.data() + payloadOff;
        const size_t nextOff = offset + alignUp(alignUp(sizeof(UINT), payloadAlign) + payloadSize, sizeof(void*));
        if (nextOff > srcBytes.size() && payloadOff + payloadSize != srcBytes.size()) {
            return false;
        }

        if (!skipSubobject) {
            if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE) {
                std::memcpy(&out.rootSignature, payloadPtr, sizeof(out.rootSignature));
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS ||
                       rawTag == 0x17u || rawTag == 0x18u) {
                D3D12_SHADER_BYTECODE bc{};
                std::memcpy(&bc, payloadPtr, sizeof(bc));
                if (bc.BytecodeLength > 0u) {
                    out.hasAnyShader = true;
                    if (!IsDesktopDxbcOrDxilBytecode(bc)) {
                        out.allShadersDesktopBytecode = false;
                    }
                }
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS) {
                    out.ps = bc;
                    out.graphicsDesc.PS = bc;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.primaryShader = bc;
                    out.hasPrimaryShader = true;
                    out.isMesh = false;
                    out.graphicsDesc.VS = bc;
                } else if (rawTag == 0x18u && bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.primaryShader = bc;
                    out.hasPrimaryShader = true;
                    out.isMesh = true;
                    out.graphicsDesc.VS = bc;
                } else if (rawTag == 0x17u && bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasAmplificationShader = true;
                } else if ((rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS ||
                            rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS) &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasUnsupportedStages = true;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS &&
                           bc.pShaderBytecode && bc.BytecodeLength > 0u) {
                    out.hasComputeShader = true;
                }
                if (!appendDesktop(desktopTag, &bc, sizeof(bc), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) {
                D3D12_BLEND_DESC blend{};
                std::memcpy(&blend, payloadPtr, sizeof(blend));
                out.graphicsDesc.BlendState = blend;
                if (blend.AlphaToCoverageEnable != FALSE) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagAlphaToCoverage;
                }
                if (blend.RenderTarget[0].BlendEnable != FALSE) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagRt0BlendEnable;
                }
                if (!appendDesktop(desktopTag, &blend, sizeof(blend), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER ||
                       rawTag == 0x65u || rawTag == 0x66u) {
                D3D12_CULL_MODE cull = D3D12_CULL_MODE_BACK;
                BOOL frontCcw = FALSE;
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) {
                    D3D12_RASTERIZER_DESC rs{};
                    std::memcpy(&rs, payloadPtr, sizeof(rs));
                    out.graphicsDesc.RasterizerState = rs;
                    cull = rs.CullMode;
                    frontCcw = rs.FrontCounterClockwise;
                } else if (rawTag == 0x65u) {
                    D3D12_RASTERIZER_DESC1 rs1{};
                    std::memcpy(&rs1, payloadPtr, sizeof(rs1));
                    out.graphicsDesc.RasterizerState.FillMode = rs1.FillMode;
                    out.graphicsDesc.RasterizerState.CullMode = rs1.CullMode;
                    out.graphicsDesc.RasterizerState.FrontCounterClockwise = rs1.FrontCounterClockwise;
                    out.graphicsDesc.RasterizerState.DepthBias = static_cast<INT>(rs1.DepthBias);
                    out.graphicsDesc.RasterizerState.DepthBiasClamp = rs1.DepthBiasClamp;
                    out.graphicsDesc.RasterizerState.SlopeScaledDepthBias = rs1.SlopeScaledDepthBias;
                    out.graphicsDesc.RasterizerState.DepthClipEnable = rs1.DepthClipEnable;
                    out.graphicsDesc.RasterizerState.MultisampleEnable = rs1.MultisampleEnable;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable = rs1.AntialiasedLineEnable;
                    out.graphicsDesc.RasterizerState.ForcedSampleCount = rs1.ForcedSampleCount;
                    out.graphicsDesc.RasterizerState.ConservativeRaster = rs1.ConservativeRaster;
                    cull = rs1.CullMode;
                    frontCcw = rs1.FrontCounterClockwise;
                } else {
                    D3D12_RASTERIZER_DESC2 rs2{};
                    std::memcpy(&rs2, payloadPtr, sizeof(rs2));
                    out.graphicsDesc.RasterizerState.FillMode = rs2.FillMode;
                    out.graphicsDesc.RasterizerState.CullMode = rs2.CullMode;
                    out.graphicsDesc.RasterizerState.FrontCounterClockwise = rs2.FrontCounterClockwise;
                    out.graphicsDesc.RasterizerState.DepthBias = static_cast<INT>(rs2.DepthBias);
                    out.graphicsDesc.RasterizerState.DepthBiasClamp = rs2.DepthBiasClamp;
                    out.graphicsDesc.RasterizerState.SlopeScaledDepthBias = rs2.SlopeScaledDepthBias;
                    out.graphicsDesc.RasterizerState.DepthClipEnable = rs2.DepthClipEnable;
                    out.graphicsDesc.RasterizerState.MultisampleEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE ||
                         rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW)
                            ? TRUE : FALSE;
                    out.graphicsDesc.RasterizerState.AntialiasedLineEnable =
                        (rs2.LineRasterizationMode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED)
                            ? TRUE : FALSE;
                    out.graphicsDesc.RasterizerState.ForcedSampleCount = rs2.ForcedSampleCount;
                    out.graphicsDesc.RasterizerState.ConservativeRaster = rs2.ConservativeRaster;
                    cull = rs2.CullMode;
                    frontCcw = rs2.FrontCounterClockwise;
                }
                if (cull == D3D12_CULL_MODE_NONE) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagCullNone;
                } else if (cull == D3D12_CULL_MODE_FRONT) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagCullFront;
                }
                if (frontCcw == FALSE) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagFrontClockwise;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL ||
                       rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
                       rawTag == 0x64u) {
                D3D12_DEPTH_WRITE_MASK writeMask = D3D12_DEPTH_WRITE_MASK_ALL;
                if (rawTag == 0x64u) {
                    D3D12_DEPTH_STENCIL_DESC2 ds2{};
                    std::memcpy(&ds2, payloadPtr, sizeof(ds2));
                    out.graphicsDesc.DepthStencilState.DepthEnable = ds2.DepthEnable;
                    out.graphicsDesc.DepthStencilState.DepthWriteMask = ds2.DepthWriteMask;
                    out.graphicsDesc.DepthStencilState.DepthFunc = ds2.DepthFunc;
                    out.graphicsDesc.DepthStencilState.StencilEnable = ds2.StencilEnable;
                    out.graphicsDesc.DepthStencilState.StencilReadMask = ds2.FrontFace.StencilReadMask;
                    out.graphicsDesc.DepthStencilState.StencilWriteMask = ds2.FrontFace.StencilWriteMask;
                    out.graphicsDesc.DepthStencilState.FrontFace = {
                        ds2.FrontFace.StencilFailOp, ds2.FrontFace.StencilDepthFailOp,
                        ds2.FrontFace.StencilPassOp, ds2.FrontFace.StencilFunc};
                    out.graphicsDesc.DepthStencilState.BackFace = {
                        ds2.BackFace.StencilFailOp, ds2.BackFace.StencilDepthFailOp,
                        ds2.BackFace.StencilPassOp, ds2.BackFace.StencilFunc};
                    std::memcpy(&out.depthStencil1, &out.graphicsDesc.DepthStencilState,
                                sizeof(D3D12_DEPTH_STENCIL_DESC));
                    out.depthStencil1.DepthBoundsTestEnable = ds2.DepthBoundsTestEnable;
                    out.depthBoundsTestEnable = (ds2.DepthBoundsTestEnable != FALSE);
                    writeMask = ds2.DepthWriteMask;
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
                    D3D12_DEPTH_STENCIL_DESC1 ds1{};
                    std::memcpy(&ds1, payloadPtr, sizeof(ds1));
                    out.depthStencil1 = ds1;
                    out.depthBoundsTestEnable = (ds1.DepthBoundsTestEnable != FALSE);
                    std::memcpy(&out.graphicsDesc.DepthStencilState, &ds1, sizeof(D3D12_DEPTH_STENCIL_DESC));
                    writeMask = ds1.DepthWriteMask;
                } else {
                    D3D12_DEPTH_STENCIL_DESC ds{};
                    std::memcpy(&ds, payloadPtr, sizeof(ds));
                    out.graphicsDesc.DepthStencilState = ds;
                    std::memcpy(&out.depthStencil1, &ds, sizeof(D3D12_DEPTH_STENCIL_DESC));
                    out.depthStencil1.DepthBoundsTestEnable = FALSE;
                    writeMask = ds.DepthWriteMask;
                }
                if (writeMask == D3D12_DEPTH_WRITE_MASK_ZERO) {
                    out.renderFlags |= pc_compat::kScarlettPsoFlagDepthWriteZero;
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS) {
                D3D12_RT_FORMAT_ARRAY rts{};
                std::memcpy(&rts, payloadPtr, sizeof(rts));
                if (rts.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
                    return false;
                }
                out.numRenderTargets = rts.NumRenderTargets;
                out.graphicsDesc.NumRenderTargets = rts.NumRenderTargets;
                for (UINT i = 0u; i < rts.NumRenderTargets; ++i) {
                    rts.RTFormats[i] = pc_compat::TranslateScarlettFormatToDesktop(
                        rts.RTFormats[i], pc_compat::ScarlettFormatUse::RenderTarget);
                    out.rtvFormats[i] = rts.RTFormats[i];
                    out.graphicsDesc.RTVFormats[i] = rts.RTFormats[i];
                }
                if (!appendDesktop(desktopTag, &rts, sizeof(rts), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
                DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
                std::memcpy(&dsv, payloadPtr, sizeof(dsv));
                out.originalDsvFormat = dsv;
                dsv = pc_compat::TranslateScarlettFormatToDesktop(
                    dsv, pc_compat::ScarlettFormatUse::DepthStencil);
                out.dsvFormat = dsv;
                out.graphicsDesc.DSVFormat = dsv;
                if (!appendDesktop(desktopTag, &dsv, sizeof(dsv), payloadAlign)) {
                    return false;
                }
            } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS) {
                D3D12_PIPELINE_STATE_FLAGS psoFlags = D3D12_PIPELINE_STATE_FLAG_NONE;
                std::memcpy(&psoFlags, payloadPtr, sizeof(psoFlags));
                psoFlags = TranslateScarlettPipelineStateFlags(psoFlags);
                out.graphicsDesc.Flags = psoFlags;
                if (!appendDesktop(desktopTag, &psoFlags, sizeof(psoFlags), payloadAlign)) {
                    return false;
                }
            } else {
                if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK) {
                    std::memcpy(&out.graphicsDesc.SampleMask, payloadPtr, sizeof(out.graphicsDesc.SampleMask));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT) {
                    std::memcpy(&out.graphicsDesc.InputLayout, payloadPtr, sizeof(out.graphicsDesc.InputLayout));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE) {
                    std::memcpy(&out.graphicsDesc.IBStripCutValue, payloadPtr, sizeof(out.graphicsDesc.IBStripCutValue));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
                    std::memcpy(&out.graphicsDesc.PrimitiveTopologyType, payloadPtr, sizeof(out.graphicsDesc.PrimitiveTopologyType));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC) {
                    std::memcpy(&out.graphicsDesc.SampleDesc, payloadPtr, sizeof(out.graphicsDesc.SampleDesc));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK) {
                    std::memcpy(&out.graphicsDesc.NodeMask, payloadPtr, sizeof(out.graphicsDesc.NodeMask));
                } else if (rawTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT) {
                    D3D12_STREAM_OUTPUT_DESC so{};
                    std::memcpy(&so, payloadPtr, sizeof(so));
                    if (so.NumEntries != 0u) {
                        out.hasUnsupportedStages = true;
                    }
                }
                if (!appendDesktop(desktopTag, payloadPtr, payloadSize, payloadAlign)) {
                    return false;
                }
            }
        }
        offset = (nextOff <= srcBytes.size()) ? nextOff : srcBytes.size();
    }
    return !out.desktopBytes.empty();
}

HRESULT CreateGenericTranslatedGraphicsStream(
    ScarlettDevice* self,
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream,
    bool nativeMode,
    bool mockEnabled,
    void* callerAddr,
    REFIID iid,
    void** out)
{
    TranslatedScarlettSubobjectStream translated{};
    if (!TranslateScarlettPipelineStateStream(stream, translated)) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (nativeMode || (mockEnabled && translated.hasAnyShader && translated.allShadersDesktopBytecode)) {
        ComPtr<ID3D12Device2> dev2;
        if (SUCCEEDED(self->desktop.As(&dev2)) && dev2) {
            D3D12_PIPELINE_STATE_STREAM_DESC desktopStream{};
            desktopStream.SizeInBytes = translated.desktopBytes.size();
            desktopStream.pPipelineStateSubobjectStream = translated.desktopBytes.data();
            ComPtr<ID3D12PipelineState> nativePso;
            const bool wrapGraphics = !translated.hasComputeShader && self->pipelineRegistry != nullptr;
            auto** nativeOut = wrapGraphics ? reinterpret_cast<void**>(nativePso.GetAddressOf()) : out;
            HRESULT hr = CreateWithOomRetry(
                self, "CreateGraphicsStreamX(translated_stream)", callerAddr,
                [&]() {
                    nativePso.Reset();
                    if (!wrapGraphics && out) {
                        *out = nullptr;
                    }
                    return dev2->CreatePipelineState(
                        &desktopStream,
                        wrapGraphics ? __uuidof(ID3D12PipelineState) : iid,
                        nativeOut);
                });
            if (SUCCEEDED(hr)) {
                if (wrapGraphics) {
                    hr = pipeline_binding::GraphicsPipelineView::Create(
                        *self->pipelineRegistry, nativePso.Get(),
                        translated.rootSignature, translated.rootSignature,
                        iid, out, /*diagnosticFullSampleCoverage=*/false,
                        translated.renderFlags);
                }
                return hr;
            }
            if (!mockEnabled) {
                return hr;
            }
        } else if (!mockEnabled) {
            return DXGI_ERROR_UNSUPPORTED;
        }
    }
    if (!mockEnabled || translated.hasComputeShader) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = translated.rootSignature;
    desc.PS = translated.ps;
    desc.NumRenderTargets = translated.numRenderTargets;
    for (UINT i = 0u; i < translated.numRenderTargets && i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        desc.RTVFormats[i] = translated.rtvFormats[i];
    }
    desc.DSVFormat = translated.dsvFormat;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc = {1u, 0u};
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    for (auto& target : desc.BlendState.RenderTarget) {
        target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    pc_compat::ScarlettDiagnosticPsoCache::LookupInfo lookup{};
    ComPtr<ID3D12PipelineState> native;
    auto** nativeOut = self->pipelineRegistry ? reinterpret_cast<void**>(native.GetAddressOf()) : out;
    const HRESULT createHr = CreateWithOomRetry(
        self, "CreateGraphicsStreamX(generic_stream)", callerAddr,
        [&]() {
            native.Reset();
            if (!self->pipelineRegistry) {
                *out = nullptr;
            }
            lookup = {};
            if (self->diagnosticPsoCache) {
                return self->diagnosticPsoCache->GetOrCreateGenericGraphics(
                    self->desktop.Get(), desc, iid, nativeOut, &lookup);
            }
            auto normalized = desc;
            pc_compat::NormalizeDiagnosticPsoFormats(self->desktop.Get(), normalized);
            pc_compat::NormalizeUnusedDiagnosticDsvFormat(normalized);
            return pc_compat::CreateDiagnosticGraphicsReplacement(
                self->desktop.Get(), normalized, iid, nativeOut);
        });
    HRESULT hr = createHr;
    if (SUCCEEDED(hr) && self->pipelineRegistry) {
        hr = pipeline_binding::GraphicsPipelineView::Create(
            *self->pipelineRegistry, native.Get(),
            desc.pRootSignature, desc.pRootSignature, iid, out,
            /*diagnosticFullSampleCoverage=*/true, translated.renderFlags);
        if (SUCCEEDED(hr) && *out && translated.hasPrimaryShader && !translated.hasComputeShader &&
            AsyncTranslatedPsoEnabled() &&
            pc_compat::translated_gfx::TranslatedGraphicsPolicy::Environment().Mode() !=
                pc_compat::translated_gfx::TranslatedPassPolicy::Disabled) {
            auto& pack = ObservedTranslatedPack();
            if (pack.IsLoaded()) {
                if (translated.isMesh) {
                    pack.NoteMsSchedAttempt();
                }
                if (translated.hasAmplificationShader) {
                    pack.NoteGfxSchedRejectAs();
                } else if (translated.hasUnsupportedStages) {
                    pack.NoteGfxSchedRejectStage();
                } else if (translated.primaryShader.pShaderBytecode &&
                           translated.primaryShader.BytecodeLength >= 32u) {
                    const uint32_t rejectMask = EffectiveTranslatedRejectFeatureMask(self);
                    pc_compat::translated_shader_cache::ShaderAuditEntry audit{};
                    const auto* primaryEntry = pack.FindMatchingEntry(
                        translated.isMesh ? pc_compat::translated_shader_cache::Stage::Mesh
                                          : pc_compat::translated_shader_cache::Stage::Vertex,
                        translated.primaryShader,
                        rejectMask,
                        &audit);
                    const bool hasPs = translated.ps.pShaderBytecode != nullptr &&
                        translated.ps.BytecodeLength >= 32u;
                    const pc_compat::translated_shader_cache::PackIndexEntry* psEntry = nullptr;
                    if (!primaryEntry && translated.isMesh && !audit.foundInPack &&
                        (hasPs || translated.ps.BytecodeLength == 0u)) {
                        (void)pack.FindLinkedMeshPair(
                            translated.primaryShader, translated.ps, rejectMask,
                            Enabled(L"PC_COMPAT_D3D12_SHADER_AUDIT"), primaryEntry, psEntry);
                    }
                    if (!primaryEntry) {
                        TraceTranslatedShaderAudit(translated.isMesh ? "generic-MS" : "generic-VS", audit);
                        pack.NoteGfxSchedRejectPackMiss();
                    } else {
                        bool psOk = true;
                        if (hasPs && !psEntry) {
                            psEntry = pack.FindMatchingEntry(
                                pc_compat::translated_shader_cache::Stage::Pixel,
                                translated.ps,
                                rejectMask,
                                &audit);
                            if (!psEntry) {
                                TraceTranslatedShaderAudit("generic-PS", audit);
                                pack.NoteGfxSchedRejectPackMiss();
                                psOk = false;
                            }
                        }
                        if (psOk) {
                            if (!translated.depthBoundsTestEnable) {
                                std::memcpy(&translated.depthStencil1, &translated.graphicsDesc.DepthStencilState,
                                            sizeof(D3D12_DEPTH_STENCIL_DESC));
                                translated.depthStencil1.DepthBoundsTestEnable = FALSE;
                            }
                            ScheduleTranslatedGraphicsOverlayFromEntries(
                                self, primaryEntry, psEntry, translated.isMesh,
                                translated.graphicsDesc, translated.depthStencil1,
                                translated.depthBoundsTestEnable, *out);
                        }
                    }
                } else {
                    pack.NoteGfxSchedRejectStage();
                }
            }
        }
    }
    if (self->diagnosticPsoTrace) {
        self->diagnosticPsoTrace->RecordStream2B0(hr, createHr, lookup, desc.NumRenderTargets, translated.originalDsvFormat);
    }
    return hr;
}

} // namespace

HRESULT STDMETHODCALLTYPE ScarlettDevice::CreateGraphicsStreamX(
    ScarlettDevice* self, const D3D12_PIPELINE_STATE_STREAM_DESC* stream, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!stream || !stream->pPipelineStateSubobjectStream) {
        return E_INVALIDARG;
    }
    void* const callerAddr = _ReturnAddress();
    const bool nativeMode = Enabled(L"PC_COMPAT_D3D12_NATIVE_GRAPHICS_STREAM");
    const bool mockEnabled = ScarlettGraphicsMockEnabled();
    if (!nativeMode && !mockEnabled) {
        return E_NOTIMPL;
    }
    if (self->pipelineRegistry && !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return E_NOINTERFACE;
    }
    if (stream->SizeInBytes != 0x2B0u) {
        return CreateGenericTranslatedGraphicsStream(
            self, *stream, nativeMode, mockEnabled, callerAddr, iid, out);
    }
    const auto observeOutput = [&](HRESULT hr) {
        if (!SUCCEEDED(hr) || !*out) {
            return hr;
        }
        if (Enabled(L"PC_COMPAT_D3D12_TRACE_ACTIVE_PASSES")) {
            ActivePassForensicsStore::Instance().RecordStream(*out, *stream, nullptr);
        }
        pc_compat::Scarlett3DFrameCapture::Instance().RecordPso(*out, *stream, nullptr);
        return hr;
    };
    // PCSHP graphics use a synthesized root layout. Keep title PSOs on this
    // path until the translated recorder has a production resource-state provider.
    if (nativeMode) {
        return observeOutput(CreateNativeGraphicsStream(self, *stream, iid, out));
    }
    const auto bytes = static_cast<const unsigned char*>(stream->pPipelineStateSubobjectStream);
    const auto read = [bytes]<typename T>(size_t offset, T& value) {
        std::memcpy(&value, bytes + offset, sizeof(value));
    };
    UINT rootTag = UINT_MAX, formatsTag = UINT_MAX, depthTag = UINT_MAX;
    read(0, rootTag);
    read(0x280, formatsTag);
    read(0x2A8, depthTag);
    if (rootTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE ||
        formatsTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS ||
        depthTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
        return CreateGenericTranslatedGraphicsStream(
            self, *stream, nativeMode, mockEnabled, callerAddr, iid, out);
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    read(8, desc.pRootSignature);
    read(0x30, desc.PS);
    read(0x284, desc.RTVFormats);
    read(0x2A4, desc.NumRenderTargets);
    read(0x2AC, desc.DSVFormat);
    if (desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        return E_INVALIDARG;
    }
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc = {1, 0};
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    for (auto& target : desc.BlendState.RenderTarget) {
        target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    const auto originalDsv = desc.DSVFormat;
    pc_compat::ScarlettDiagnosticPsoCache::LookupInfo lookup{};
    ComPtr<ID3D12PipelineState> native;
    auto** nativeOut = self->pipelineRegistry ? reinterpret_cast<void**>(native.GetAddressOf()) : out;
    const HRESULT createHr = CreateWithOomRetry(
        self, "CreateGraphicsStreamX(generic)", callerAddr,
        [&]() {
            native.Reset();
            if (!self->pipelineRegistry) {
                *out = nullptr;
            }
            lookup = {};
            if (self->diagnosticPsoCache) {
                return self->diagnosticPsoCache->GetOrCreateGenericGraphics(
                    self->desktop.Get(), desc, iid, nativeOut, &lookup);
            }
            auto normalized = desc;
            pc_compat::NormalizeDiagnosticPsoFormats(self->desktop.Get(), normalized);
            pc_compat::NormalizeUnusedDiagnosticDsvFormat(normalized);
            return pc_compat::CreateDiagnosticGraphicsReplacement(
                self->desktop.Get(), normalized, iid, nativeOut);
        });
    HRESULT hr = createHr;
    if (SUCCEEDED(hr) && self->pipelineRegistry) {
        const uint8_t psoRenderFlags = ExtractScarlett2B0StreamRenderFlags(*stream);
        hr = pipeline_binding::GraphicsPipelineView::Create(*self->pipelineRegistry, native.Get(),
            desc.pRootSignature, desc.pRootSignature, iid, out, /*diagnosticFullSampleCoverage=*/true,
            psoRenderFlags);
        if (SUCCEEDED(hr) && *out) {
            ScheduleTranslatedGraphicsOverlay0x2B0(self, *stream, *out);
        }
        if (!self->diagnosticPsoTrace) {
            pc_compat::Trace("[pc_compat] Scarlett graphics register 0x2B0 pso=%p native=%p root=%p -> 0x%08lX",
                             *out, native.Get(), desc.pRootSignature, static_cast<DWORD>(hr));
        }
    }
    if (self->diagnosticPsoTrace) {
        self->diagnosticPsoTrace->RecordStream2B0(hr, createHr, lookup, desc.NumRenderTargets, originalDsv);
    } else {
        pc_compat::Trace("[pc_compat] Scarlett graphics stream mock render targets=%u depth format=%u -> 0x%08lX",
                         desc.NumRenderTargets, static_cast<UINT>(desc.DSVFormat), static_cast<DWORD>(hr));
    }
    return observeOutput(hr);
}

HRESULT STDMETHODCALLTYPE ScarlettDevice::DeserializeGraphicsPipelineStateX(
    ScarlettDevice* self, const void* desc, REFIID iid, void** out)
{
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (!desc) {
        return E_INVALIDARG;
    }
    void* const callerAddr = _ReturnAddress();
    if (!ScarlettGraphicsMockEnabled()) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    const bool decline1C8 = []() noexcept {
        wchar_t value[2]{};
        const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_D3D12_DECLINE_1C8_CACHE", value, 2u);
        if (len == 1u) {
            return value[0] != L'0';
        }
        return TranslatedOnlyModeEnabled() && ObservedTranslatedPack().IsLoaded();
    }();
    if (decline1C8) {
        pc_compat::ScarlettDiagnosticPsoCache::LookupInfo declined{};
        if (self->diagnosticPsoTrace) {
            self->diagnosticPsoTrace->RecordCache1C8(DXGI_ERROR_UNSUPPORTED, DXGI_ERROR_UNSUPPORTED, declined);
        }
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (self->pipelineRegistry && !IsEqualIID(iid, __uuidof(ID3D12PipelineState))) {
        return E_NOINTERFACE;
    }
    const auto& runtime = Runtime();
    if (!runtime.serializeRootSignature) {
        return runtime.D3D12UnavailableStatus();
    }
    ComPtr<ID3D12RootSignature> root;
    const HRESULT rootHr = CreateWithOomRetry(
        self, "DeserializeGraphicsPipelineStateX(root)", callerAddr,
        [&]() {
            root.Reset();
            if (self->diagnosticPsoCache) {
                return self->diagnosticPsoCache->GetOrCreateEmptyRootSignature(
                    self->desktop.Get(), runtime.serializeRootSignature, root);
            }
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC emptyRoot{};
            emptyRoot.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            ComPtr<ID3DBlob> rootBlob;
            HRESULT serializeHr = runtime.serializeRootSignature(&emptyRoot, rootBlob.GetAddressOf(), nullptr);
            if (FAILED(serializeHr)) {
                return serializeHr;
            }
            return self->desktop->CreateRootSignature(
                0, rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(), IID_PPV_ARGS(root.GetAddressOf()));
        });
    if (FAILED(rootHr)) {
        return rootHr;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC native{};
    native.pRootSignature = root.Get();
    native.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    native.SampleDesc.Count = 1;
    native.SampleMask = UINT_MAX;
    native.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    native.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    ComPtr<ID3D12PipelineState> cached;
    auto** nativeOut = self->pipelineRegistry ? reinterpret_cast<void**>(cached.GetAddressOf()) : out;
    pc_compat::ScarlettDiagnosticPsoCache::LookupInfo lookup{};
    const HRESULT createHr = CreateWithOomRetry(
        self, "DeserializeGraphicsPipelineStateX(pso)", callerAddr,
        [&]() {
            cached.Reset();
            if (!self->pipelineRegistry) {
                *out = nullptr;
            }
            lookup = {};
            return self->diagnosticPsoCache
                ? self->diagnosticPsoCache->GetOrCreateGenericGraphics(
                    self->desktop.Get(), native, iid, nativeOut, &lookup)
                : pc_compat::CreateDiagnosticGraphicsReplacement(
                    self->desktop.Get(), native, iid, nativeOut);
        });
    HRESULT hr = createHr;
    if (SUCCEEDED(hr) && self->pipelineRegistry) {
        hr = pipeline_binding::GraphicsPipelineView::CreateUnregisteredCacheOutput(cached.Get(), iid, out);
    }
    if (self->diagnosticPsoTrace) {
        self->diagnosticPsoTrace->RecordCache1C8(hr, createHr, lookup);
    } else {
        pc_compat::Trace("[pc_compat] Scarlett cached graphics mock -> 0x%08lX", static_cast<DWORD>(hr));
    }
    return hr;
}

void NoteSrvSlotInvalidatedShared(SIZE_T destination) noexcept;
uint32_t LoadSrvSlotInvGenShared(SIZE_T destination) noexcept;

namespace {

inline UINT64 MixDeviceHash64(UINT64 h) noexcept
{
    h ^= h >> 30u;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27u;
    h *= 0x94D049BB133111EBull;
    h ^= h >> 31u;
    return h;
}

inline UINT64 HashDeviceBytes64(const void* data, size_t len, UINT64 seed) noexcept
{
    UINT64 h = seed ^ 0xCBF29CE484222325ull;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t i = 0u;
    for (; i + 8u <= len; i += 8u) {
        UINT64 w = 0ull;
        std::memcpy(&w, p + i, sizeof(w));
        h ^= w;
        h *= 0x100000001B3ull;
    }
    for (; i < len; ++i) {
        h ^= static_cast<UINT64>(p[i]);
        h *= 0x100000001B3ull;
    }
    return MixDeviceHash64(h);
}

inline UINT ResolveConcreteViewSliceCount(UINT firstSlice, UINT requestedCount, UINT totalSlices) noexcept
{
    const UINT safeTotal = totalSlices ? totalSlices : 1u;
    const UINT clampedFirst = (firstSlice < safeTotal) ? firstSlice : (safeTotal - 1u);
    const UINT remaining = safeTotal - clampedFirst;
    if (requestedCount == 0u || requestedCount == UINT_MAX) {
        return remaining;
    }
    return (std::min)(requestedCount, remaining);
}

inline bool IsMultiPlaneDxgiFormatLocal(DXGI_FORMAT fmt) noexcept
{
    switch (fmt) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_NV12:
    case DXGI_FORMAT_420_OPAQUE:
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016:
        return true;
    default:
        return false;
    }
}

inline bool TryGetResourceDescWithoutMaterializing(
    const ScarlettDevice* self,
    ID3D12Resource* resource,
    D3D12_RESOURCE_DESC& outDesc,
    bool& outIsMaterialized,
    UINT64& outResourceToken,
    bool* outIsTrackedScarlett = nullptr) noexcept
{
    outDesc = {};
    outIsMaterialized = true;
    outResourceToken = 0ull;
    if (outIsTrackedScarlett) {
        *outIsTrackedScarlett = false;
    }
    if (!resource) {
        return false;
    }
    ID3D12Resource* unwrapped = resource;
    auto* const sr = pc_compat::ScarlettResource::TryFromResource(resource);
    if (sr) {
        if (outIsTrackedScarlett) {
            *outIsTrackedScarlett = true;
        }
        if (!sr->IsMaterialized()) {
            outDesc = sr->PlannedNativeDesc();
            outIsMaterialized = false;
            return true;
        }
        unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
        if (!unwrapped) {
            return false;
        }
    }
    if (self && self->resourceRegistry) {
        pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
        if (self->resourceRegistry->TryPeekByNativeMetadata(unwrapped, meta)) {
            outDesc = meta.desc;
            outResourceToken = meta.token;
            outIsMaterialized = true;
            return true;
        }
    }
    if (sr) {
        // Materialized non-registry ScarlettResource (e.g. CreateCommittedResource with titleAddr==0)
        // already caches native->GetDesc() in PlannedNativeDesc(); avoid COM virtual GetDesc().
        outDesc = sr->PlannedNativeDesc();
        outIsMaterialized = true;
        return true;
    }
    outDesc = unwrapped->GetDesc();
    outIsMaterialized = true;
    return true;
}

inline void ClampSrvDescToResource(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    const auto clampMipAndLod = [&](UINT& mostDetailed, UINT& mipLevels, float& minLod) noexcept {
        if (mostDetailed >= mips) {
            mostDetailed = mips - 1u;
        }
        const UINT rem = mips - mostDetailed;
        if (mipLevels == 0u) {
            mipLevels = rem;
        } else if (mipLevels != UINT_MAX && mipLevels > rem) {
            mipLevels = rem;
        }
        if (!std::isfinite(minLod) || minLod < 0.0f) {
            minLod = 0.0f;
        }
    };
    switch (desc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D:
        clampMipAndLod(desc.Texture1D.MostDetailedMip, desc.Texture1D.MipLevels, desc.Texture1D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        clampMipAndLod(desc.Texture1DArray.MostDetailedMip, desc.Texture1DArray.MipLevels, desc.Texture1DArray.ResourceMinLODClamp);
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2D:
        clampMipAndLod(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels, desc.Texture2D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        clampMipAndLod(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels, desc.Texture2DArray.ResourceMinLODClamp);
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    case D3D12_SRV_DIMENSION_TEXTURE3D:
        clampMipAndLod(desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels, desc.Texture3D.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBE:
        clampMipAndLod(desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels, desc.TextureCube.ResourceMinLODClamp);
        break;
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        clampMipAndLod(desc.TextureCubeArray.MostDetailedMip, desc.TextureCubeArray.MipLevels, desc.TextureCubeArray.ResourceMinLODClamp);
        if (desc.TextureCubeArray.First2DArrayFace >= slices) {
            desc.TextureCubeArray.First2DArrayFace = 0u;
        }
        {
            const UINT maxCubes = (slices - desc.TextureCubeArray.First2DArrayFace) / 6u;
            if (maxCubes > 0u) {
                if (desc.TextureCubeArray.NumCubes == 0u ||
                    desc.TextureCubeArray.NumCubes == UINT_MAX ||
                    desc.TextureCubeArray.NumCubes > maxCubes) {
                    desc.TextureCubeArray.NumCubes = maxCubes;
                }
            }
        }
        break;
    default:
        break;
    }
}

inline void ClampUavDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_UNORDERED_ACCESS_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        if (IsMultiPlaneDxgiFormatLocal(rdesc.Format)) {
            desc.Texture2D.PlaneSlice = (desc.Texture2D.PlaneSlice <= 1u) ? desc.Texture2D.PlaneSlice : 0u;
        } else {
            desc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        if (IsMultiPlaneDxgiFormatLocal(rdesc.Format)) {
            desc.Texture2DArray.PlaneSlice = (desc.Texture2DArray.PlaneSlice <= 1u) ? desc.Texture2DArray.PlaneSlice : 0u;
        } else {
            desc.Texture2DArray.PlaneSlice = 0u;
        }
        break;
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
        if (desc.Texture3D.MipSlice >= mips) {
            desc.Texture3D.MipSlice = mips - 1u;
        }
        const UINT mipDepth = (std::max)(1u, slices >> desc.Texture3D.MipSlice);
        if (desc.Texture3D.FirstWSlice >= mipDepth) {
            desc.Texture3D.FirstWSlice = mipDepth - 1u;
        }
        desc.Texture3D.WSize = ResolveConcreteViewSliceCount(
            desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mipDepth);
        break;
    }
    default:
        break;
    }
}

inline void ClampRtvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_RENDER_TARGET_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        desc.ViewDimension == D3D12_RTV_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        if (IsMultiPlaneDxgiFormatLocal(rdesc.Format)) {
            desc.Texture2D.PlaneSlice = (desc.Texture2D.PlaneSlice <= 1u) ? desc.Texture2D.PlaneSlice : 0u;
        } else {
            desc.Texture2D.PlaneSlice = 0u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        if (IsMultiPlaneDxgiFormatLocal(rdesc.Format)) {
            desc.Texture2DArray.PlaneSlice = (desc.Texture2DArray.PlaneSlice <= 1u) ? desc.Texture2DArray.PlaneSlice : 0u;
        } else {
            desc.Texture2DArray.PlaneSlice = 0u;
        }
        break;
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
        if (desc.Texture3D.MipSlice >= mips) {
            desc.Texture3D.MipSlice = mips - 1u;
        }
        const UINT mipDepth = (std::max)(1u, slices >> desc.Texture3D.MipSlice);
        if (desc.Texture3D.FirstWSlice >= mipDepth) {
            desc.Texture3D.FirstWSlice = mipDepth - 1u;
        }
        desc.Texture3D.WSize = ResolveConcreteViewSliceCount(
            desc.Texture3D.FirstWSlice, desc.Texture3D.WSize, mipDepth);
        break;
    }
    default:
        break;
    }
}

inline void ClampDsvDescToResourceLocal(
    const D3D12_RESOURCE_DESC& rdesc, D3D12_DEPTH_STENCIL_VIEW_DESC& desc) noexcept
{
    if (rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        return;
    }
    const UINT mips = rdesc.MipLevels ? static_cast<UINT>(rdesc.MipLevels) : 1u;
    const UINT slices = rdesc.DepthOrArraySize ? static_cast<UINT>(rdesc.DepthOrArraySize) : 1u;
    switch (desc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D:
        if (desc.Texture1D.MipSlice >= mips) {
            desc.Texture1D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY:
        if (desc.Texture1DArray.MipSlice >= mips) {
            desc.Texture1DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture1DArray.FirstArraySlice >= slices) {
            desc.Texture1DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture1DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture1DArray.FirstArraySlice, desc.Texture1DArray.ArraySize, slices);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2D:
        if (desc.Texture2D.MipSlice >= mips) {
            desc.Texture2D.MipSlice = mips - 1u;
        }
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
        if (desc.Texture2DArray.MipSlice >= mips) {
            desc.Texture2DArray.MipSlice = mips - 1u;
        }
        if (desc.Texture2DArray.FirstArraySlice >= slices) {
            desc.Texture2DArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DArray.FirstArraySlice, desc.Texture2DArray.ArraySize, slices);
        break;
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
        if (desc.Texture2DMSArray.FirstArraySlice >= slices) {
            desc.Texture2DMSArray.FirstArraySlice = slices - 1u;
        }
        desc.Texture2DMSArray.ArraySize = ResolveConcreteViewSliceCount(
            desc.Texture2DMSArray.FirstArraySlice, desc.Texture2DMSArray.ArraySize, slices);
        break;
    default:
        break;
    }
}

struct StdViewSlotMemoEntry {
    const ScarlettDevice* device = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* revMapPtr = nullptr;
    const ID3D12Resource* resource = nullptr;
    UINT64 resourceToken = 0ull;
    SIZE_T destPtr = 0u;
    UINT64 descHash = 0ull;
    UINT64 invEpoch = 0ull;
    UINT64 revMapEpoch = 0ull;
    uint32_t slotInvGen = 0u;
    uint8_t hasDesc = 0u;
    uint8_t isBuffer = 0u;
    uint8_t revMapEpochKind = 0u;
    uint8_t descBytesLen = 0u;
    uint8_t isMirrored = 0u;
    uint8_t needsInvEpoch = 0u;
    uint8_t valid = 0u;
    std::array<uint8_t, 48> viewDescCopy{};
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> nativeBytes{};
};

constexpr size_t kStdSrvSlotSetCount = 2048u;
constexpr size_t kStdUavSlotSetCount = 1024u;
constexpr size_t kStdSrvInputSetCount = 1024u;
constexpr size_t kStdUavInputSetCount = 512u;
constexpr size_t kStdViewWays = 2u;

struct StdViewSlotSet {
    std::array<StdViewSlotMemoEntry, kStdViewWays> ways{};
    uint8_t nextVictim = 0u;
};

struct StdViewInputMemoEntry {
    const ScarlettDevice* device = nullptr;
    const void* descriptorsPtr = nullptr;
    const void* revMapPtr = nullptr;
    const ID3D12Resource* resource = nullptr;
    UINT64 resourceToken = 0ull;
    SIZE_T lastNativeCpu = 0u;
    UINT64 descHash = 0ull;
    UINT64 invEpoch = 0ull;
    UINT64 revMapEpoch = 0ull;
    uint8_t hasDesc = 0u;
    uint8_t isBuffer = 0u;
    uint8_t revMapEpochKind = 0u;
    uint8_t descBytesLen = 0u;
    uint8_t needsInvEpoch = 0u;
    uint8_t valid = 0u;
    std::array<uint8_t, 48> viewDescCopy{};
    std::array<uint8_t, pc_compat::kMaxTrackedDescriptorBytes> nativeBytes{};
};

struct StdViewInputSet {
    std::array<StdViewInputMemoEntry, kStdViewWays> ways{};
    uint8_t nextVictim = 0u;
};

inline void StoreStdViewSlotMemo(
    StdViewSlotSet* slotSet,
    const ScarlettDevice* self,
    const ID3D12Resource* resource,
    UINT64 resourceToken,
    SIZE_T destPtr,
    UINT64 descHash,
    UINT64 invEpoch,
    UINT64 revMapEpoch,
    uint32_t slotInvGen,
    uint8_t hasDesc,
    uint8_t isBuffer,
    uint8_t revMapEpochKind,
    uint8_t descBytesLen,
    uint8_t isMirrored,
    uint8_t needsInvEpoch,
    const void* descCopy,
    size_t descCopyLen,
    const uint8_t* nativeBytes) noexcept
{
    if (!slotSet) {
        return;
    }
    StdViewSlotMemoEntry* dst = nullptr;
    for (size_t w = 0u; w < kStdViewWays; ++w) {
        if (slotSet->ways[w].valid == 0u ||
            (slotSet->ways[w].destPtr == destPtr && slotSet->ways[w].device == self)) {
            dst = &slotSet->ways[w];
            break;
        }
    }
    if (!dst) {
        const size_t victim = static_cast<size_t>(slotSet->nextVictim) & (kStdViewWays - 1u);
        slotSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
        dst = &slotSet->ways[victim];
    }
    dst->device = self;
    dst->descriptorsPtr = self->descriptors.get();
    dst->revMapPtr = self->descriptorReverseMap.get();
    dst->resource = resource;
    dst->resourceToken = resourceToken;
    dst->destPtr = destPtr;
    dst->descHash = descHash;
    dst->invEpoch = invEpoch;
    dst->revMapEpoch = revMapEpoch;
    dst->slotInvGen = slotInvGen;
    dst->hasDesc = hasDesc;
    dst->isBuffer = isBuffer;
    dst->revMapEpochKind = revMapEpochKind;
    dst->descBytesLen = descBytesLen;
    dst->isMirrored = isMirrored;
    dst->needsInvEpoch = needsInvEpoch;
    if (hasDesc && descCopy && descCopyLen <= sizeof(dst->viewDescCopy)) {
        std::memcpy(dst->viewDescCopy.data(), descCopy, descCopyLen);
    }
    std::memcpy(dst->nativeBytes.data(), nativeBytes, descBytesLen);
    dst->valid = 1u;
}

inline void StoreStdViewInputMemo(
    StdViewInputSet* inputSet,
    const ScarlettDevice* self,
    const ID3D12Resource* resource,
    UINT64 resourceToken,
    SIZE_T lastNativeCpu,
    UINT64 descHash,
    UINT64 invEpoch,
    UINT64 revMapEpoch,
    uint8_t hasDesc,
    uint8_t isBuffer,
    uint8_t revMapEpochKind,
    uint8_t descBytesLen,
    uint8_t needsInvEpoch,
    const void* descCopy,
    size_t descCopyLen,
    const uint8_t* nativeBytes) noexcept
{
    if (!inputSet || lastNativeCpu == 0u) {
        return;
    }
    StdViewInputMemoEntry* dst = nullptr;
    for (size_t w = 0u; w < kStdViewWays; ++w) {
        auto& e = inputSet->ways[w];
        if (e.valid == 0u ||
            (e.descHash == descHash && e.device == self && e.resource == resource &&
             e.resourceToken == resourceToken && e.hasDesc == hasDesc &&
             (!hasDesc || (descCopy && std::memcmp(e.viewDescCopy.data(), descCopy, descCopyLen) == 0)))) {
            dst = &e;
            break;
        }
    }
    if (!dst) {
        const size_t victim = static_cast<size_t>(inputSet->nextVictim) & (kStdViewWays - 1u);
        inputSet->nextVictim = static_cast<uint8_t>(victim ^ 1u);
        dst = &inputSet->ways[victim];
    }
    dst->device = self;
    dst->descriptorsPtr = self->descriptors.get();
    dst->revMapPtr = self->descriptorReverseMap.get();
    dst->resource = resource;
    dst->resourceToken = resourceToken;
    dst->lastNativeCpu = lastNativeCpu;
    dst->descHash = descHash;
    dst->invEpoch = invEpoch;
    dst->revMapEpoch = revMapEpoch;
    dst->hasDesc = hasDesc;
    dst->isBuffer = isBuffer;
    dst->revMapEpochKind = revMapEpochKind;
    dst->descBytesLen = descBytesLen;
    dst->needsInvEpoch = needsInvEpoch;
    if (hasDesc && descCopy && descCopyLen <= sizeof(dst->viewDescCopy)) {
        std::memcpy(dst->viewDescCopy.data(), descCopy, descCopyLen);
    }
    std::memcpy(dst->nativeBytes.data(), nativeBytes, descBytesLen);
    dst->valid = 1u;
}

void STDMETHODCALLTYPE CreateShaderResourceViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sanitizedFallback{};
        const D3D12_SHADER_RESOURCE_VIEW_DESC* fallbackDesc = desc;
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback)) &&
            sanitizedFallback.ViewDimension == D3D12_SRV_DIMENSION_BUFFER &&
            (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferSrvFlagStridedTyped) != 0u) {
            sanitizedFallback.Buffer.Flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(
                static_cast<UINT>(sanitizedFallback.Buffer.Flags) & ~kScarlettBufferSrvFlagStridedTyped);
            fallbackDesc = &sanitizedFallback;
        }
        self->desktop->CreateShaderResourceView(pc_compat::ScarlettResource::Unwrap(resource), fallbackDesc, dest);
        return;
    }
    auto& phase = GetPhaseProfileCounters();
    ScopedPhaseTimer srvTimer(phase.srvWriteTicks, &phase.srvWriteCount);

    D3D12_SHADER_RESOURCE_VIEW_DESC translated{};
    bool hasDescSnap = false;
    const D3D12_SHADER_RESOURCE_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        hasDescSnap = true;
        if (ScarlettGraphicsMockEnabled()) {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::ShaderResource);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        if (translated.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            translated.Buffer.Flags = static_cast<D3D12_BUFFER_SRV_FLAGS>(
                static_cast<UINT>(translated.Buffer.Flags) & ~kScarlettBufferSrvFlagStridedTyped);
        }
        translated.Shader4ComponentMapping = SanitizeSrvComponentMapping(translated.Shader4ComponentMapping);
        effectiveDesc = &translated;
    }

    D3D12_RESOURCE_DESC rdesc{};
    bool isMaterialized = true;
    UINT64 resourceToken = 0ull;
    bool isTrackedScarlett = false;
    const bool hasRdesc = TryGetResourceDescWithoutMaterializing(
        self, resource, rdesc, isMaterialized, resourceToken, &isTrackedScarlett);
    if (hasDescSnap && hasRdesc) {
        ClampSrvDescToResource(rdesc, translated);
    }

    const bool isBufferView =
        (hasDescSnap && translated.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) ||
        (!hasDescSnap && hasRdesc && rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    // Live resource + monotonic resourceToken is ABA-free without global invEpoch checks;
    // only non-registry ScarlettResource wrappers (resourceToken == 0) need invEpoch.
    const bool needsInvEpoch = (resource != nullptr && resourceToken == 0ull);
    const UINT64 curInvEpoch = needsInvEpoch
        ? (isBufferView
               ? g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)
               : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire))
        : 0ull;
    const UINT trackedBytes = self->descriptorReverseMap ? self->descriptorReverseMap->DescriptorBytes() : 0u;
    const bool canSlotMemo =
        isMaterialized &&
        (resource == nullptr || resourceToken != 0ull || isTrackedScarlett) &&
        self->descriptorReverseMap != nullptr &&
        trackedBytes > 0u &&
        trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes &&
        dest.ptr != 0u;

    StdViewSlotSet* slotSet = nullptr;
    StdViewInputSet* inputSet = nullptr;
    UINT64 descHash = 0ull;
    const uint32_t preWriteSlotInvGen = canSlotMemo ? LoadSrvSlotInvGenShared(dest.ptr) : 0u;
    if (canSlotMemo) {
        static thread_local std::unique_ptr<std::array<StdViewSlotSet, kStdSrvSlotSetCount>> tlStdSrvCache;
        if (!tlStdSrvCache) {
            tlStdSrvCache.reset(new (std::nothrow) std::array<StdViewSlotSet, kStdSrvSlotSetCount>{});
        }
        static thread_local std::unique_ptr<std::array<StdViewInputSet, kStdSrvInputSetCount>> tlStdSrvInputCache;
        if (!tlStdSrvInputCache) {
            tlStdSrvInputCache.reset(new (std::nothrow) std::array<StdViewInputSet, kStdSrvInputSetCount>{});
        }
        descHash = hasDescSnap
            ? HashDeviceBytes64(&translated, sizeof(translated),
                                reinterpret_cast<UINT64>(resource) ^ 0x517CC1B727220A95ull)
            : MixDeviceHash64(reinterpret_cast<UINT64>(resource) ^ 0x9E3779B97F4A7C15ull);
        if (tlStdSrvCache) {
            const UINT64 slotHash = MixDeviceHash64(
                static_cast<UINT64>(dest.ptr) ^ (reinterpret_cast<UINT64>(self) * 0x9E3779B97F4A7C15ull));
            slotSet = &(*tlStdSrvCache)[static_cast<size_t>(slotHash) & (kStdSrvSlotSetCount - 1u)];
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                auto& e = slotSet->ways[w];
                if (e.valid != 0u &&
                    e.destPtr == dest.ptr &&
                    e.descHash == descHash &&
                    e.resource == resource &&
                    e.resourceToken == resourceToken &&
                    e.device == self &&
                    e.descriptorsPtr == self->descriptors.get() &&
                    e.revMapPtr == self->descriptorReverseMap.get() &&
                    (!e.needsInvEpoch || e.invEpoch == curInvEpoch) &&
                    e.hasDesc == (hasDescSnap ? 1u : 0u) &&
                    e.isBuffer == (isBufferView ? 1u : 0u) &&
                    e.descBytesLen == static_cast<uint8_t>(trackedBytes) &&
                    (!hasDescSnap || std::memcmp(e.viewDescCopy.data(), &translated, sizeof(translated)) == 0)) {
                    bool slotMatched = false;
                    if (e.isMirrored != 0u && e.slotInvGen == preWriteSlotInvGen) {
                        uint8_t curDestBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                        slotMatched =
                            FastSehCopyCurrentProcessMemory(
                                curDestBytes, reinterpret_cast<const void*>(dest.ptr), trackedBytes) &&
                            std::memcmp(curDestBytes, e.nativeBytes.data(), trackedBytes) == 0;
                    } else {
                        D3D12_CPU_DESCRIPTOR_HANDLE reusedNative{};
                        slotMatched = self->descriptors->TryReuseIdenticalSrvSlot(
                            dest.ptr, e.nativeBytes.data(), trackedBytes, &reusedNative);
                    }
                    if (slotMatched) {
                        const UINT64 curRevEp = self->descriptorReverseMap->EvictionEpochForKind(
                            static_cast<pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind>(
                                e.revMapEpochKind));
                        if (e.revMapEpoch == curRevEp ||
                            self->descriptorReverseMap->HasBytes(
                                e.nativeBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Srv)) {
                            e.revMapEpoch = curRevEp;
                            return;
                        }
                    }
                    break;
                }
            }
        }
        // L1b cross-slot content memo for standard CreateShaderResourceView (staging ring slots).
        if (tlStdSrvInputCache) {
            inputSet = &(*tlStdSrvInputCache)[static_cast<size_t>(descHash) & (kStdSrvInputSetCount - 1u)];
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                auto& e = inputSet->ways[w];
                if (e.valid == 0u ||
                    e.descHash != descHash ||
                    e.resource != resource ||
                    e.resourceToken != resourceToken ||
                    e.device != self ||
                    e.descriptorsPtr != self->descriptors.get() ||
                    e.revMapPtr != self->descriptorReverseMap.get() ||
                    (e.needsInvEpoch && e.invEpoch != curInvEpoch) ||
                    e.hasDesc != (hasDescSnap ? 1u : 0u) ||
                    e.isBuffer != (isBufferView ? 1u : 0u) ||
                    e.descBytesLen != static_cast<uint8_t>(trackedBytes) ||
                    (hasDescSnap && std::memcmp(e.viewDescCopy.data(), &translated, sizeof(translated)) != 0)) {
                    continue;
                }
                const UINT64 curRevEp = self->descriptorReverseMap->EvictionEpochForKind(
                    static_cast<pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind>(
                        e.revMapEpochKind));
                if (e.revMapEpoch != curRevEp &&
                    !self->descriptorReverseMap->HasBytes(
                        e.nativeBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Srv)) {
                    break;
                }
                e.revMapEpoch = curRevEp;
                D3D12_CPU_DESCRIPTOR_HANDLE reusedNative{};
                bool fastMirrored = false;
                bool copiedOk = false;
                if (self->descriptors->TryReuseIdenticalSrvSlot(
                        dest.ptr, e.nativeBytes.data(), trackedBytes, &reusedNative, &fastMirrored)) {
                    copiedOk = true;
                } else if (e.lastNativeCpu != 0u && e.lastNativeCpu != dest.ptr) {
                    uint8_t srcBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    if (FastSehCopyCurrentProcessMemory(
                            srcBytes, reinterpret_cast<const void*>(e.lastNativeCpu), trackedBytes) &&
                        std::memcmp(srcBytes, e.nativeBytes.data(), trackedBytes) == 0 &&
                        self->descriptors->CopyDescriptorsSimple(
                            1u, dest, {e.lastNativeCpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == S_OK) {
                        uint8_t dstBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                        if (FastSehCopyCurrentProcessMemory(
                                dstBytes, reinterpret_cast<const void*>(dest.ptr), trackedBytes) &&
                            std::memcmp(dstBytes, e.nativeBytes.data(), trackedBytes) == 0) {
                            e.lastNativeCpu = dest.ptr;
                            fastMirrored = true;
                            copiedOk = true;
                        }
                    }
                }
                if (copiedOk) {
                    StoreStdViewSlotMemo(
                        slotSet, self, resource, resourceToken, dest.ptr, descHash,
                        e.invEpoch, e.revMapEpoch, preWriteSlotInvGen,
                        e.hasDesc, e.isBuffer, e.revMapEpochKind, e.descBytesLen,
                        fastMirrored ? 1u : 0u, e.needsInvEpoch,
                        hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                        e.nativeBytes.data());
                    return;
                }
                break;
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
    UINT nativeBytesLen = 0u;
    bool writtenMirrored = false;
    const HRESULT hr = self->descriptors->CreateShaderResourceViewWithNativeCpu(
        resource, effectiveDesc, dest, &nativeCpu,
        nativeBytes, static_cast<UINT>(sizeof(nativeBytes)), &nativeBytesLen, &writtenMirrored);
    if (SUCCEEDED(hr) && self->descriptorReverseMap && nativeCpu.ptr != 0u) {
        auto* sr = pc_compat::ScarlettResource::TryFromResource(resource);
        pc_compat::DescriptorProvenance prov{};
        prov.kind = pc_compat::DescriptorProvenanceKind::Srv;
        prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
        prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
        const bool postMat = (!sr || sr->IsMaterialized());
        D3D12_RESOURCE_DESC finalRdesc = rdesc;
        bool hasFinalRdesc = hasRdesc;
        if (!postMat) {
            prov.srvResource = nullptr;
            prov.srvLazyHandle = sr->GetLazyHandle();
            finalRdesc = sr->PlannedNativeDesc();
            hasFinalRdesc = true;
        } else {
            ID3D12Resource* unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
            prov.srvResource = unwrapped;
            if (unwrapped && !hasFinalRdesc) {
                finalRdesc = unwrapped->GetDesc();
                hasFinalRdesc = true;
            }
        }
        if (hasFinalRdesc) {
            prov.srvWidth = static_cast<UINT>((std::min)(finalRdesc.Width, static_cast<UINT64>(UINT_MAX)));
            prov.srvHeight = finalRdesc.Height;
            prov.uavDepth = static_cast<UINT>(finalRdesc.DepthOrArraySize ? finalRdesc.DepthOrArraySize : 1u);
            prov.srvFormat = (effectiveDesc && effectiveDesc->Format != DXGI_FORMAT_UNKNOWN)
                ? effectiveDesc->Format : finalRdesc.Format;
        } else if (effectiveDesc && effectiveDesc->Format != DXGI_FORMAT_UNKNOWN) {
            prov.srvFormat = effectiveDesc->Format;
        }
        if (effectiveDesc) {
            prov.srvDimension = effectiveDesc->ViewDimension;
            prov.srvComponentMapping = SanitizeSrvComponentMapping(effectiveDesc->Shader4ComponentMapping);
            const UINT totalDepthOrArray = prov.uavDepth ? prov.uavDepth : 1u;
            const auto fillMip = [&](UINT mostDetailed, UINT mipLevels, float minLod) noexcept {
                if (hasFinalRdesc && finalRdesc.MipLevels > 0u) {
                    const UINT maxMip = static_cast<UINT>(finalRdesc.MipLevels) - 1u;
                    prov.srvMostDetailedMip = (std::min)(mostDetailed, maxMip);
                    const UINT rem = static_cast<UINT>(finalRdesc.MipLevels) - prov.srvMostDetailedMip;
                    prov.srvMipLevels = (mipLevels == 0u || mipLevels == UINT_MAX)
                        ? rem
                        : (std::min)(mipLevels, rem);
                } else {
                    prov.srvMostDetailedMip = mostDetailed;
                    prov.srvMipLevels = mipLevels;
                }
                prov.srvMinLodClamp = (std::isfinite(minLod) && minLod > 0.0f) ? minLod : 0.0f;
            };
            switch (effectiveDesc->ViewDimension) {
            case D3D12_SRV_DIMENSION_BUFFER:
                prov.srvTitleFirstElement = effectiveDesc->Buffer.FirstElement;
                prov.srvTitleNumElements = effectiveDesc->Buffer.NumElements;
                prov.srvTitleStride = effectiveDesc->Buffer.StructureByteStride;
                prov.srvBufferFlags = static_cast<UINT>(effectiveDesc->Buffer.Flags);
                prov.srvHeight = 1u;
                prov.uavDepth = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                if (hasFinalRdesc) {
                    prov.srvTitleByteSize = finalRdesc.Width;
                }
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                fillMip(effectiveDesc->Texture1D.MostDetailedMip,
                        effectiveDesc->Texture1D.MipLevels,
                        effectiveDesc->Texture1D.ResourceMinLODClamp);
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
                fillMip(effectiveDesc->Texture1DArray.MostDetailedMip,
                        effectiveDesc->Texture1DArray.MipLevels,
                        effectiveDesc->Texture1DArray.ResourceMinLODClamp);
                prov.uavFirstWSlice = (effectiveDesc->Texture1DArray.FirstArraySlice < totalDepthOrArray)
                    ? effectiveDesc->Texture1DArray.FirstArraySlice
                    : (totalDepthOrArray - 1u);
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    prov.uavFirstWSlice, effectiveDesc->Texture1DArray.ArraySize, totalDepthOrArray);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                fillMip(effectiveDesc->Texture2D.MostDetailedMip,
                        effectiveDesc->Texture2D.MipLevels,
                        effectiveDesc->Texture2D.ResourceMinLODClamp);
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                fillMip(effectiveDesc->Texture2DArray.MostDetailedMip,
                        effectiveDesc->Texture2DArray.MipLevels,
                        effectiveDesc->Texture2DArray.ResourceMinLODClamp);
                prov.uavFirstWSlice = (effectiveDesc->Texture2DArray.FirstArraySlice < totalDepthOrArray)
                    ? effectiveDesc->Texture2DArray.FirstArraySlice
                    : (totalDepthOrArray - 1u);
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    prov.uavFirstWSlice, effectiveDesc->Texture2DArray.ArraySize, totalDepthOrArray);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMS:
                prov.srvMostDetailedMip = 0u;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
                prov.srvMostDetailedMip = 0u;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = (effectiveDesc->Texture2DMSArray.FirstArraySlice < totalDepthOrArray)
                    ? effectiveDesc->Texture2DMSArray.FirstArraySlice
                    : (totalDepthOrArray - 1u);
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    prov.uavFirstWSlice, effectiveDesc->Texture2DMSArray.ArraySize, totalDepthOrArray);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                fillMip(effectiveDesc->Texture3D.MostDetailedMip,
                        effectiveDesc->Texture3D.MipLevels,
                        effectiveDesc->Texture3D.ResourceMinLODClamp);
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = totalDepthOrArray;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                fillMip(effectiveDesc->TextureCube.MostDetailedMip,
                        effectiveDesc->TextureCube.MipLevels,
                        effectiveDesc->TextureCube.ResourceMinLODClamp);
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = (std::min)(6u, totalDepthOrArray);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
                fillMip(effectiveDesc->TextureCubeArray.MostDetailedMip,
                        effectiveDesc->TextureCubeArray.MipLevels,
                        effectiveDesc->TextureCubeArray.ResourceMinLODClamp);
                prov.uavFirstWSlice = (effectiveDesc->TextureCubeArray.First2DArrayFace < totalDepthOrArray)
                    ? effectiveDesc->TextureCubeArray.First2DArrayFace
                    : 0u;
                {
                    const UINT remFaces = totalDepthOrArray - prov.uavFirstWSlice;
                    const UINT reqCubes = effectiveDesc->TextureCubeArray.NumCubes;
                    const UINT reqFaces = (reqCubes == 0u || reqCubes == UINT_MAX || reqCubes > remFaces / 6u)
                        ? (remFaces - (remFaces % 6u))
                        : (reqCubes * 6u);
                    prov.uavWSize = reqFaces ? reqFaces : (std::min)(6u, totalDepthOrArray);
                }
                break;
            default:
                break;
            }
        } else {
            prov.srvComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (hasFinalRdesc) {
                prov.srvMostDetailedMip = 0u;
                prov.srvMipLevels = finalRdesc.MipLevels ? static_cast<UINT>(finalRdesc.MipLevels) : 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = prov.uavDepth;
                switch (finalRdesc.Dimension) {
                case D3D12_RESOURCE_DIMENSION_BUFFER:
                    prov.srvDimension = D3D12_SRV_DIMENSION_BUFFER;
                    prov.srvTitleByteSize = finalRdesc.Width;
                    break;
                case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                    prov.srvDimension = (finalRdesc.DepthOrArraySize > 1u)
                        ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY
                        : D3D12_SRV_DIMENSION_TEXTURE1D;
                    break;
                case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
                    if (finalRdesc.SampleDesc.Count > 1u) {
                        prov.srvDimension = (finalRdesc.DepthOrArraySize > 1u)
                            ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY
                            : D3D12_SRV_DIMENSION_TEXTURE2DMS;
                    } else {
                        prov.srvDimension = (finalRdesc.DepthOrArraySize > 1u)
                            ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY
                            : D3D12_SRV_DIMENSION_TEXTURE2D;
                    }
                    break;
                case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                    prov.srvDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                    break;
                default:
                    break;
                }
            }
        }
        UINT64 postRevEp = 0ull;
        auto postEpKind = pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Global;
        bool recorded = false;
        if (trackedBytes > 0u && nativeBytesLen >= trackedBytes) {
            recorded = self->descriptorReverseMap->RecordFromBytes(
                nativeBytes, trackedBytes, nativeCpu.ptr, prov, &postRevEp, &postEpKind);
        } else {
            recorded = self->descriptorReverseMap->RecordFromCpuSlotWithEpoch(
                nativeCpu.ptr, prov, &postRevEp, &postEpKind);
        }
        if (recorded && nativeBytesLen >= trackedBytes && trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes) {
            static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) <= sizeof(StdViewSlotMemoEntry::viewDescCopy));
            StoreStdViewSlotMemo(
                slotSet, self, resource, resourceToken, dest.ptr, descHash,
                curInvEpoch, postRevEp, preWriteSlotInvGen,
                hasDescSnap ? 1u : 0u, isBufferView ? 1u : 0u,
                static_cast<uint8_t>(postEpKind), static_cast<uint8_t>(trackedBytes),
                writtenMirrored ? 1u : 0u, needsInvEpoch ? 1u : 0u,
                hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                nativeBytes);
            StoreStdViewInputMemo(
                inputSet, self, resource, resourceToken,
                writtenMirrored ? dest.ptr : nativeCpu.ptr, descHash,
                curInvEpoch, postRevEp,
                hasDescSnap ? 1u : 0u, isBufferView ? 1u : 0u,
                static_cast<uint8_t>(postEpKind), static_cast<uint8_t>(trackedBytes),
                needsInvEpoch ? 1u : 0u,
                hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                nativeBytes);
        }
    }
    if (FAILED(hr)) {
        NoteSrvSlotInvalidatedShared(dest.ptr);
        if (slotSet) {
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                if (slotSet->ways[w].valid != 0u &&
                    slotSet->ways[w].destPtr == dest.ptr &&
                    slotSet->ways[w].device == self) {
                    slotSet->ways[w].valid = 0u;
                }
            }
        }
        static std::atomic<UINT> failCount{0};
        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 16u) {
            D3D12_SHADER_RESOURCE_VIEW_DESC snapshot{};
            const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateShaderResourceView "
                             "dest=0x%llX resource=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                             static_cast<unsigned long long>(dest.ptr), resource, desc,
                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
        }
    }
}

void STDMETHODCALLTYPE CreateUnorderedAccessViewFast(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    ID3D12Resource* counter,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC sanitizedFallback{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* fallbackDesc = desc;
        if (desc && FastSehCopyCurrentProcessMemory(&sanitizedFallback, desc, sizeof(sanitizedFallback)) &&
            sanitizedFallback.ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
            (static_cast<UINT>(sanitizedFallback.Buffer.Flags) & kScarlettBufferUavFlagStridedTyped) != 0u) {
            sanitizedFallback.Buffer.Flags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
                static_cast<UINT>(sanitizedFallback.Buffer.Flags) & ~kScarlettBufferUavFlagStridedTyped);
            fallbackDesc = &sanitizedFallback;
        }
        self->desktop->CreateUnorderedAccessView(
            pc_compat::ScarlettResource::Unwrap(resource),
            pc_compat::ScarlettResource::Unwrap(counter),
            fallbackDesc, dest);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC translated{};
    bool hasDescSnap = false;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        hasDescSnap = true;
        if (ScarlettGraphicsMockEnabled()) {
            const DXGI_FORMAT mapped = pc_compat::view_reconcile_detail::StripSrgbDxgiFormat(
                TranslateScarlettFormatToDesktop(translated.Format, ScarlettFormatUse::UnorderedAccess));
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        if (translated.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            translated.Buffer.Flags = static_cast<D3D12_BUFFER_UAV_FLAGS>(
                static_cast<UINT>(translated.Buffer.Flags) & ~kScarlettBufferUavFlagStridedTyped);
        }
        effectiveDesc = &translated;
    }

    D3D12_RESOURCE_DESC rdesc{};
    bool isMaterialized = true;
    UINT64 resourceToken = 0ull;
    bool isTrackedScarlett = false;
    const bool hasRdesc = TryGetResourceDescWithoutMaterializing(
        self, resource, rdesc, isMaterialized, resourceToken, &isTrackedScarlett);
    if (hasDescSnap && hasRdesc) {
        ClampUavDescToResourceLocal(rdesc, translated);
    }

    const bool isBufferView =
        (hasDescSnap && translated.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) ||
        (!hasDescSnap && hasRdesc && rdesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool needsInvEpoch = (resource != nullptr && resourceToken == 0ull);
    const UINT64 curInvEpoch = needsInvEpoch
        ? (isBufferView
               ? g_srvWriteBufInvalidateEpoch.load(std::memory_order_acquire)
               : g_srvWriteTexInvalidateEpoch.load(std::memory_order_acquire))
        : 0ull;
    const UINT trackedBytes = self->descriptorReverseMap ? self->descriptorReverseMap->DescriptorBytes() : 0u;
    const bool canSlotMemo =
        counter == nullptr &&
        isMaterialized &&
        (resource == nullptr || resourceToken != 0ull || isTrackedScarlett) &&
        self->descriptorReverseMap != nullptr &&
        trackedBytes > 0u &&
        trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes &&
        dest.ptr != 0u;

    StdViewSlotSet* slotSet = nullptr;
    StdViewInputSet* inputSet = nullptr;
    UINT64 descHash = 0ull;
    const uint32_t preWriteSlotInvGen = canSlotMemo ? LoadSrvSlotInvGenShared(dest.ptr) : 0u;
    if (canSlotMemo) {
        static thread_local std::unique_ptr<std::array<StdViewSlotSet, kStdUavSlotSetCount>> tlStdUavCache;
        if (!tlStdUavCache) {
            tlStdUavCache.reset(new (std::nothrow) std::array<StdViewSlotSet, kStdUavSlotSetCount>{});
        }
        static thread_local std::unique_ptr<std::array<StdViewInputSet, kStdUavInputSetCount>> tlStdUavInputCache;
        if (!tlStdUavInputCache) {
            tlStdUavInputCache.reset(new (std::nothrow) std::array<StdViewInputSet, kStdUavInputSetCount>{});
        }
        descHash = hasDescSnap
            ? HashDeviceBytes64(&translated, sizeof(translated),
                                reinterpret_cast<UINT64>(resource) ^ 0xA0761D6478BD642Full)
            : MixDeviceHash64(reinterpret_cast<UINT64>(resource) ^ 0xD6E8FEB86659FD93ull);
        const UINT64 curRevEp = self->descriptorReverseMap->UavEvictionEpoch();
        if (tlStdUavCache) {
            const UINT64 slotHash = MixDeviceHash64(
                static_cast<UINT64>(dest.ptr) ^ (reinterpret_cast<UINT64>(self) * 0x9E3779B97F4A7C15ull));
            slotSet = &(*tlStdUavCache)[static_cast<size_t>(slotHash) & (kStdUavSlotSetCount - 1u)];
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                auto& e = slotSet->ways[w];
                if (e.valid != 0u &&
                    e.destPtr == dest.ptr &&
                    e.descHash == descHash &&
                    e.resource == resource &&
                    e.resourceToken == resourceToken &&
                    e.device == self &&
                    e.descriptorsPtr == self->descriptors.get() &&
                    e.revMapPtr == self->descriptorReverseMap.get() &&
                    (!e.needsInvEpoch || e.invEpoch == curInvEpoch) &&
                    e.hasDesc == (hasDescSnap ? 1u : 0u) &&
                    e.isBuffer == (isBufferView ? 1u : 0u) &&
                    e.descBytesLen == static_cast<uint8_t>(trackedBytes) &&
                    (!hasDescSnap || std::memcmp(e.viewDescCopy.data(), &translated, sizeof(translated)) == 0)) {
                    bool slotMatched = false;
                    if (e.isMirrored != 0u && e.slotInvGen == preWriteSlotInvGen) {
                        uint8_t curDestBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                        slotMatched =
                            FastSehCopyCurrentProcessMemory(
                                curDestBytes, reinterpret_cast<const void*>(dest.ptr), trackedBytes) &&
                            std::memcmp(curDestBytes, e.nativeBytes.data(), trackedBytes) == 0;
                    } else {
                        D3D12_CPU_DESCRIPTOR_HANDLE reusedNative{};
                        slotMatched = self->descriptors->TryReuseIdenticalSrvSlot(
                            dest.ptr, e.nativeBytes.data(), trackedBytes, &reusedNative);
                    }
                    if (slotMatched) {
                        if (e.revMapEpoch == curRevEp ||
                            self->descriptorReverseMap->HasBytes(
                                e.nativeBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Uav)) {
                            e.revMapEpoch = curRevEp;
                            return;
                        }
                    }
                    break;
                }
            }
        }
        if (tlStdUavInputCache) {
            inputSet = &(*tlStdUavInputCache)[static_cast<size_t>(descHash) & (kStdUavInputSetCount - 1u)];
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                auto& e = inputSet->ways[w];
                if (e.valid == 0u ||
                    e.descHash != descHash ||
                    e.resource != resource ||
                    e.resourceToken != resourceToken ||
                    e.device != self ||
                    e.descriptorsPtr != self->descriptors.get() ||
                    e.revMapPtr != self->descriptorReverseMap.get() ||
                    (e.needsInvEpoch && e.invEpoch != curInvEpoch) ||
                    e.hasDesc != (hasDescSnap ? 1u : 0u) ||
                    e.isBuffer != (isBufferView ? 1u : 0u) ||
                    e.descBytesLen != static_cast<uint8_t>(trackedBytes) ||
                    (hasDescSnap && std::memcmp(e.viewDescCopy.data(), &translated, sizeof(translated)) != 0)) {
                    continue;
                }
                if (e.revMapEpoch != curRevEp &&
                    !self->descriptorReverseMap->HasBytes(
                        e.nativeBytes.data(), trackedBytes, pc_compat::DescriptorProvenanceKind::Uav)) {
                    break;
                }
                e.revMapEpoch = curRevEp;
                D3D12_CPU_DESCRIPTOR_HANDLE reusedNative{};
                bool fastMirrored = false;
                bool copiedOk = false;
                if (self->descriptors->TryReuseIdenticalSrvSlot(
                        dest.ptr, e.nativeBytes.data(), trackedBytes, &reusedNative, &fastMirrored)) {
                    copiedOk = true;
                } else if (e.lastNativeCpu != 0u && e.lastNativeCpu != dest.ptr) {
                    uint8_t srcBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                    if (FastSehCopyCurrentProcessMemory(
                            srcBytes, reinterpret_cast<const void*>(e.lastNativeCpu), trackedBytes) &&
                        std::memcmp(srcBytes, e.nativeBytes.data(), trackedBytes) == 0 &&
                        self->descriptors->CopyDescriptorsSimple(
                            1u, dest, {e.lastNativeCpu}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) == S_OK) {
                        uint8_t dstBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                        if (FastSehCopyCurrentProcessMemory(
                                dstBytes, reinterpret_cast<const void*>(dest.ptr), trackedBytes) &&
                            std::memcmp(dstBytes, e.nativeBytes.data(), trackedBytes) == 0) {
                            e.lastNativeCpu = dest.ptr;
                            fastMirrored = true;
                            copiedOk = true;
                        }
                    }
                }
                if (copiedOk) {
                    StoreStdViewSlotMemo(
                        slotSet, self, resource, resourceToken, dest.ptr, descHash,
                        e.invEpoch, e.revMapEpoch, preWriteSlotInvGen,
                        e.hasDesc, e.isBuffer, e.revMapEpochKind, e.descBytesLen,
                        fastMirrored ? 1u : 0u, e.needsInvEpoch,
                        hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                        e.nativeBytes.data());
                    return;
                }
                break;
            }
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE nativeCpu{};
    const HRESULT hr = self->descriptors->CreateUnorderedAccessViewWithNativeCpu(
        resource, counter, effectiveDesc, dest, &nativeCpu);
    if (SUCCEEDED(hr) && self->descriptorReverseMap && nativeCpu.ptr != 0u) {
        auto* sr = pc_compat::ScarlettResource::TryFromResource(resource);
        pc_compat::DescriptorProvenance prov{};
        prov.kind = pc_compat::DescriptorProvenanceKind::Uav;
        prov.titleDestCpuHandle = static_cast<UINT64>(dest.ptr);
        prov.nativeStagingCpuHandle = static_cast<UINT64>(nativeCpu.ptr);
        const bool postMat = (!sr || sr->IsMaterialized());
        D3D12_RESOURCE_DESC finalRdesc = rdesc;
        bool hasFinalRdesc = hasRdesc;
        if (!postMat) {
            prov.srvResource = nullptr;
            prov.srvLazyHandle = sr->GetLazyHandle();
            finalRdesc = sr->PlannedNativeDesc();
            hasFinalRdesc = true;
        } else {
            ID3D12Resource* unwrapped = pc_compat::ScarlettResource::UnwrapIfMaterialized(resource);
            prov.srvResource = unwrapped;
            if (unwrapped && !hasFinalRdesc) {
                finalRdesc = unwrapped->GetDesc();
                hasFinalRdesc = true;
            }
        }
        if (hasFinalRdesc) {
            prov.srvWidth = static_cast<UINT>((std::min)(finalRdesc.Width, static_cast<UINT64>(UINT_MAX)));
            prov.srvHeight = finalRdesc.Height;
            prov.uavDepth = static_cast<UINT>(finalRdesc.DepthOrArraySize ? finalRdesc.DepthOrArraySize : 1u);
            prov.srvFormat = (hasDescSnap && translated.Format != DXGI_FORMAT_UNKNOWN)
                ? translated.Format : finalRdesc.Format;
        } else if (hasDescSnap && translated.Format != DXGI_FORMAT_UNKNOWN) {
            prov.srvFormat = translated.Format;
        }
        if (hasDescSnap) {
            prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(translated.ViewDimension);
            const UINT totalSlices = prov.uavDepth ? prov.uavDepth : 1u;
            switch (translated.ViewDimension) {
            case D3D12_UAV_DIMENSION_BUFFER: {
                prov.srvHeight = 1u;
                prov.uavDepth = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                prov.srvTitleFirstElement = translated.Buffer.FirstElement;
                prov.srvTitleNumElements = translated.Buffer.NumElements;
                prov.srvTitleStride = translated.Buffer.StructureByteStride;
                prov.srvBufferFlags = static_cast<UINT>(translated.Buffer.Flags);
                UINT elemBytes = 0u;
                if ((translated.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0) {
                    elemBytes = 4u;
                } else if (translated.Buffer.StructureByteStride > 0u) {
                    elemBytes = translated.Buffer.StructureByteStride;
                } else {
                    elemBytes = pc_compat::srv_backing::TypedBufferElementBytes(prov.srvFormat);
                }
                if (elemBytes > 0u) {
                    if (translated.Buffer.FirstElement <=
                        (std::numeric_limits<UINT64>::max)() / static_cast<UINT64>(elemBytes)) {
                        prov.srvResolvedOffsetBytes =
                            translated.Buffer.FirstElement * static_cast<UINT64>(elemBytes);
                    }
                    const UINT64 span =
                        static_cast<UINT64>(translated.Buffer.NumElements) * static_cast<UINT64>(elemBytes);
                    prov.srvTitleByteSize = (span > 0ull) ? span : (hasFinalRdesc ? finalRdesc.Width : 0ull);
                } else if (hasFinalRdesc) {
                    prov.srvTitleByteSize = finalRdesc.Width;
                }
                break;
            }
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                prov.srvMostDetailedMip = translated.Texture1D.MipSlice;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
                prov.srvMostDetailedMip = translated.Texture1DArray.MipSlice;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = translated.Texture1DArray.FirstArraySlice;
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    translated.Texture1DArray.FirstArraySlice, translated.Texture1DArray.ArraySize, totalSlices);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                prov.srvMostDetailedMip = translated.Texture2D.MipSlice;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                prov.srvMostDetailedMip = translated.Texture2DArray.MipSlice;
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = translated.Texture2DArray.FirstArraySlice;
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    translated.Texture2DArray.FirstArraySlice, translated.Texture2DArray.ArraySize, totalSlices);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D: {
                prov.srvMostDetailedMip = translated.Texture3D.MipSlice;
                prov.srvMipLevels = 1u;
                const UINT mipDepth = (std::max)(1u, totalSlices >> translated.Texture3D.MipSlice);
                prov.uavFirstWSlice = translated.Texture3D.FirstWSlice;
                prov.uavWSize = ResolveConcreteViewSliceCount(
                    translated.Texture3D.FirstWSlice, translated.Texture3D.WSize, mipDepth);
                break;
            }
            default:
                break;
            }
        } else if (hasFinalRdesc) {
            switch (finalRdesc.Dimension) {
            case D3D12_RESOURCE_DIMENSION_BUFFER:
                prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(D3D12_UAV_DIMENSION_BUFFER);
                prov.srvTitleByteSize = finalRdesc.Width;
                prov.uavDepth = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = 1u;
                break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
                prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(
                    finalRdesc.DepthOrArraySize > 1u ? D3D12_UAV_DIMENSION_TEXTURE1DARRAY
                                                     : D3D12_UAV_DIMENSION_TEXTURE1D);
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = prov.uavDepth;
                break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
                prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(
                    finalRdesc.DepthOrArraySize > 1u ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY
                                                     : D3D12_UAV_DIMENSION_TEXTURE2D);
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = prov.uavDepth;
                break;
            case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
                prov.srvDimension = static_cast<D3D12_SRV_DIMENSION>(D3D12_UAV_DIMENSION_TEXTURE3D);
                prov.srvMipLevels = 1u;
                prov.uavFirstWSlice = 0u;
                prov.uavWSize = prov.uavDepth;
                break;
            default:
                break;
            }
        }
        uint8_t nativeBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
        UINT64 postRevEp = 0ull;
        bool hasBytes = false;
        bool recorded = false;
        if (trackedBytes > 0u && trackedBytes <= pc_compat::kMaxTrackedDescriptorBytes &&
            FastSehCopyCurrentProcessMemory(nativeBytes, reinterpret_cast<const void*>(nativeCpu.ptr), trackedBytes)) {
            hasBytes = true;
            recorded = self->descriptorReverseMap->RecordFromBytes(
                nativeBytes, trackedBytes, nativeCpu.ptr, prov, &postRevEp);
        } else {
            recorded = self->descriptorReverseMap->RecordFromCpuSlotWithEpoch(
                nativeCpu.ptr, prov, &postRevEp);
        }
        if (recorded && hasBytes) {
            static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= sizeof(StdViewSlotMemoEntry::viewDescCopy));
            bool destMirrored = false;
            if (dest.ptr != 0u && dest.ptr != nativeCpu.ptr) {
                uint8_t destBytes[pc_compat::kMaxTrackedDescriptorBytes]{};
                destMirrored =
                    FastSehCopyCurrentProcessMemory(
                        destBytes, reinterpret_cast<const void*>(dest.ptr), trackedBytes) &&
                    std::memcmp(destBytes, nativeBytes, trackedBytes) == 0;
            }
            StoreStdViewSlotMemo(
                slotSet, self, resource, resourceToken, dest.ptr, descHash,
                curInvEpoch, postRevEp, preWriteSlotInvGen,
                hasDescSnap ? 1u : 0u, isBufferView ? 1u : 0u,
                static_cast<uint8_t>(pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Uav),
                static_cast<uint8_t>(trackedBytes),
                destMirrored ? 1u : 0u, needsInvEpoch ? 1u : 0u,
                hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                nativeBytes);
            StoreStdViewInputMemo(
                inputSet, self, resource, resourceToken,
                destMirrored ? dest.ptr : nativeCpu.ptr, descHash,
                curInvEpoch, postRevEp,
                hasDescSnap ? 1u : 0u, isBufferView ? 1u : 0u,
                static_cast<uint8_t>(pc_compat::ScarlettDescriptorReverseMap::EvictionEpochKind::Uav),
                static_cast<uint8_t>(trackedBytes),
                needsInvEpoch ? 1u : 0u,
                hasDescSnap ? static_cast<const void*>(&translated) : nullptr, sizeof(translated),
                nativeBytes);
        }
    }
    if (FAILED(hr)) {
        NoteSrvSlotInvalidatedShared(dest.ptr);
        if (slotSet) {
            for (size_t w = 0u; w < kStdViewWays; ++w) {
                if (slotSet->ways[w].valid != 0u &&
                    slotSet->ways[w].destPtr == dest.ptr &&
                    slotSet->ways[w].device == self) {
                    slotSet->ways[w].valid = 0u;
                }
            }
        }
        static std::atomic<UINT> failCount{0};
        const UINT sample = failCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (sample <= 16u) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC snapshot{};
            const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
            pc_compat::Trace("[pc_compat] Scarlett typed descriptor op=CreateUnorderedAccessView "
                             "dest=0x%llX resource=%p counter=%p desc=%p readable=%u fmt=%u dim=%u -> 0x%08lX (sample %u/16)",
                             static_cast<unsigned long long>(dest.ptr), resource, counter, desc,
                             readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                             static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr), sample);
        }
    }
}

void STDMETHODCALLTYPE CreateRenderTargetViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_RENDER_TARGET_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        self->desktop->CreateRenderTargetView(pc_compat::ScarlettResource::Unwrap(resource), desc, dest);
        return;
    }
    D3D12_RENDER_TARGET_VIEW_DESC translated{};
    const D3D12_RENDER_TARGET_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        if (ScarlettGraphicsMockEnabled()) {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::RenderTarget);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        D3D12_RESOURCE_DESC rdesc{};
        bool isMat = false;
        UINT64 unusedToken = 0ull;
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc, isMat, unusedToken)) {
            ClampRtvDescToResourceLocal(rdesc, translated);
        }
        effectiveDesc = &translated;
    }
    const HRESULT hr = self->descriptors->CreateRenderTargetView(resource, effectiveDesc, dest);
    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
        D3D12_RENDER_TARGET_VIEW_DESC snapshot{};
        const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=RTV title=0x%llX resource=%p "
                         "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                         static_cast<unsigned long long>(dest.ptr), resource, desc,
                         readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                         static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
    }
}

void STDMETHODCALLTYPE CreateDepthStencilViewSafe(
    ScarlettDevice* self,
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
    D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    if (!self) {
        return;
    }
    if (!self->descriptors) {
        self->desktop->CreateDepthStencilView(pc_compat::ScarlettResource::Unwrap(resource), desc, dest);
        return;
    }
    D3D12_DEPTH_STENCIL_VIEW_DESC translated{};
    const D3D12_DEPTH_STENCIL_VIEW_DESC* effectiveDesc = desc;
    if (desc && FastSehCopyCurrentProcessMemory(&translated, desc, sizeof(translated))) {
        if (ScarlettGraphicsMockEnabled()) {
            const DXGI_FORMAT mapped = TranslateScarlettFormatToDesktop(
                translated.Format, ScarlettFormatUse::DepthStencil);
            if (mapped != translated.Format) {
                translated.Format = mapped;
            }
        }
        D3D12_RESOURCE_DESC rdesc{};
        bool isMat = false;
        UINT64 unusedToken = 0ull;
        if (TryGetResourceDescWithoutMaterializing(self, resource, rdesc, isMat, unusedToken)) {
            ClampDsvDescToResourceLocal(rdesc, translated);
        }
        effectiveDesc = &translated;
    }
    const HRESULT hr = self->descriptors->CreateDepthStencilView(resource, effectiveDesc, dest);
    if (FAILED(hr) || Enabled(L"PC_COMPAT_D3D12_TRACE_ATTACHMENT_WRITES")) {
        D3D12_DEPTH_STENCIL_VIEW_DESC snapshot{};
        const bool readable = desc && FastSehCopyCurrentProcessMemory(&snapshot, desc, sizeof(snapshot));
        pc_compat::Trace("[pc_compat] Scarlett attachment write kind=DSV title=0x%llX resource=%p "
                         "desc=%p descReadable=%u viewFormat=%u viewDimension=%u hr=0x%08lX",
                         static_cast<unsigned long long>(dest.ptr), resource, desc,
                         readable ? 1u : 0u, static_cast<UINT>(snapshot.Format),
                         static_cast<UINT>(snapshot.ViewDimension), static_cast<DWORD>(hr));
    }
}

inline void PrepareDesktopResourceDescAndClear(
    ID3D12Device& desktop,
    const D3D12_RESOURCE_DESC* pDesc,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    D3D12_RESOURCE_DESC& outDescStorage,
    const D3D12_RESOURCE_DESC*& outEffectiveDesc,
    D3D12_CLEAR_VALUE& outClearStorage,
    const D3D12_CLEAR_VALUE*& outEffectiveClear,
    bool& outSynthesizedClear,
    bool allowImplicitColorUav = false,
    bool* outAddedImplicitUav = nullptr) noexcept
{
    outEffectiveDesc = pDesc;
    outEffectiveClear = pOptimizedClearValue;
    outSynthesizedClear = false;
    if (outAddedImplicitUav) {
        *outAddedImplicitUav = false;
    }
    if (!pDesc) {
        return;
    }
    constexpr UINT kValidDesktopFlagsMask =
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) |
        static_cast<UINT>(D3D12_RESOURCE_FLAG_VIDEO_DECODE_REFERENCE_ONLY);
    const DXGI_FORMAT translatedResFmt =
        pc_compat::TranslateScarlettFormatToDesktop(pDesc->Format, pc_compat::ScarlettFormatUse::Resource);
    const bool hasScarlettFormat = (translatedResFmt != pDesc->Format);
    const bool hasScarlettLayout = pDesc->Layout > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
    const bool hasExtraFlags = (static_cast<UINT>(pDesc->Flags) & ~kValidDesktopFlagsMask) != 0u;
    const bool hasInvalid3dDs =
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    const bool hasInvalidDenySrv =
        (pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0;
    auto isShaderReadableDepthFamily = [](DXGI_FORMAT fmt) noexcept -> bool {
        return fmt == DXGI_FORMAT_R32_TYPELESS ||
               fmt == DXGI_FORMAT_R16_TYPELESS ||
               fmt == DXGI_FORMAT_R24G8_TYPELESS ||
               fmt == DXGI_FORMAT_R32G8X24_TYPELESS ||
               pc_compat::IsDepthStencilDxgiFormat(fmt);
    };
    const bool hasStrippableDepthDenySrv =
        (pDesc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
        isShaderReadableDepthFamily(translatedResFmt);
    const bool isNonBufferTex = (pDesc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool hasPromotableDepthFmt =
        isNonBufferTex &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
        pc_compat::scarlett_format_policy_detail::PromoteDepthFormatToTypeless(translatedResFmt) != DXGI_FORMAT_UNKNOWN &&
        pc_compat::scarlett_format_policy_detail::PromoteDepthFormatToTypeless(translatedResFmt) != translatedResFmt;
    const bool hasPromotableColorRtUavFmt =
        isNonBufferTex &&
        (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) != 0 &&
        (pc_compat::scarlett_format_policy_detail::PromoteColorRtUavFormatToTypeless(translatedResFmt) != DXGI_FORMAT_UNKNOWN ||
         translatedResFmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
         translatedResFmt == DXGI_FORMAT_B5G5R5A1_UNORM ||
         translatedResFmt == DXGI_FORMAT_R9G9B9E5_SHAREDEXP);
    const bool wantsImplicitColorUav =
        allowImplicitColorUav &&
        TranslatedOnlyModeEnabled() &&
        isNonBufferTex &&
        pDesc->SampleDesc.Count <= 1u &&
        !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
        !(pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        (pDesc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0 &&
        !pc_compat::view_reconcile_detail::IsBlockCompressedDxgiFormat(translatedResFmt);
    if (hasScarlettFormat || hasScarlettLayout || hasExtraFlags ||
        (ScarlettGraphicsMockEnabled() &&
         (hasInvalid3dDs || hasInvalidDenySrv || hasStrippableDepthDenySrv ||
          hasPromotableDepthFmt || hasPromotableColorRtUavFmt || wantsImplicitColorUav))) {
        if (pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            outDescStorage = *pDesc;
            outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                static_cast<UINT>(pc_compat::TranslateScarlettResourceFlagsToDesktop(
                    pDesc->Flags, D3D12_RESOURCE_DIMENSION_BUFFER)) &
                ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
            if (hasScarlettLayout) {
                outDescStorage.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            }
        } else {
            outDescStorage = pc_compat::SanitizeScarlettResourceDesc(desktop, *pDesc);
            if (hasStrippableDepthDenySrv ||
                ((outDescStorage.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 &&
                 (outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0 &&
                 isShaderReadableDepthFamily(outDescStorage.Format))) {
                outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                    static_cast<UINT>(outDescStorage.Flags) &
                    ~static_cast<UINT>(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
            }
            if (wantsImplicitColorUav &&
                outDescStorage.SampleDesc.Count <= 1u &&
                !(outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
                !(outDescStorage.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
                !pc_compat::view_reconcile_detail::IsBlockCompressedDxgiFormat(outDescStorage.Format)) {
                const DXGI_FORMAT uavQueryFmt = pc_compat::ResolveScarlettQueryFormat(
                    outDescStorage.Format, /*forDepthStencil=*/false, /*forUav=*/true);
                D3D12_FEATURE_DATA_FORMAT_SUPPORT uavSupport{};
                if (pc_compat::scarlett_format_policy_detail::QueryFormatSupport(
                        desktop, uavQueryFmt, uavSupport) &&
                    pc_compat::scarlett_format_policy_detail::SupportsTypedUavStore(uavSupport)) {
                    outDescStorage.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
                        static_cast<UINT>(outDescStorage.Flags) |
                        static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
                    if (outAddedImplicitUav) {
                        *outAddedImplicitUav = true;
                    }
                }
            }
            if (pDesc->Alignment != 0ull && outDescStorage.Alignment == 0ull) {
                outDescStorage.Alignment = pDesc->Alignment;
            }
        }
        outEffectiveDesc = &outDescStorage;
    }

    const D3D12_RESOURCE_DESC& eff = *outEffectiveDesc;
    const bool isBuffer = (eff.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER);
    const bool hasRt = (eff.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    const bool hasDs = (eff.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    if (isBuffer || hasRt == hasDs) {
        // Desktop D3D12 forbids non-null pOptimizedClearValue on buffers or non-RT/non-DS textures.
        outEffectiveClear = nullptr;
        return;
    }
    if (!pOptimizedClearValue) {
        DXGI_FORMAT preferredViewFmt = DXGI_FORMAT_UNKNOWN;
        if (pDesc->Format != DXGI_FORMAT_UNKNOWN) {
            preferredViewFmt = pc_compat::TranslateScarlettFormatToDesktop(
                pDesc->Format,
                hasDs ? pc_compat::ScarlettFormatUse::DepthStencil : pc_compat::ScarlettFormatUse::RenderTarget);
        }
        outEffectiveClear = pc_compat::ResolveScarlettOptimizedClearValue(
            eff, nullptr, outClearStorage, preferredViewFmt);
        outSynthesizedClear = (outEffectiveClear != nullptr);
    } else if (ScarlettGraphicsMockEnabled()) {
        D3D12_CLEAR_VALUE snap{};
        if (FastSehCopyCurrentProcessMemory(&snap, pOptimizedClearValue, sizeof(snap))) {
            const DXGI_FORMAT mappedClearFmt = pc_compat::TranslateScarlettFormatToDesktop(
                snap.Format,
                hasDs ? pc_compat::ScarlettFormatUse::DepthStencil : pc_compat::ScarlettFormatUse::RenderTarget);
            if (mappedClearFmt != snap.Format || outEffectiveDesc != pDesc) {
                snap.Format = mappedClearFmt;
                outEffectiveClear = pc_compat::ResolveScarlettOptimizedClearValue(
                    eff, &snap, outClearStorage, mappedClearFmt);
                outSynthesizedClear = (outEffectiveClear != nullptr);
            }
        }
    }
}

HRESULT STDMETHODCALLTYPE CreateCommittedResourceWithClear(
    ScarlettDevice* self,
    const D3D12_HEAP_PROPERTIES* pHeapProperties,
    D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialResourceState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riidResource,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    const bool heapAllowsImplicitUav =
        pHeapProperties != nullptr &&
        pHeapProperties->Type != D3D12_HEAP_TYPE_UPLOAD &&
        pHeapProperties->Type != D3D12_HEAP_TYPE_READBACK;
    bool addedImplicitUav = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized,
        heapAllowsImplicitUav, &addedImplicitUav);
    const D3D12_HEAP_FLAGS sanitizedHeapFlags = pc_compat::SanitizeScarlettHeapFlags(HeapFlags);
    const D3D12_RESOURCE_STATES sanitizedInitialState =
        pc_compat::SanitizeScarlettInitialResourceState(InitialResourceState);
    HRESULT hr = self->desktop->CreateCommittedResource(
        pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState, effectiveClear, riidResource, ppvResource);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateCommittedResource(
            pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState, effectiveClear, riidResource, ppvResource);
    }
    if (FAILED(hr) && addedImplicitUav && effectiveDesc == &sanitizedDesc) {
        sanitizedDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(sanitizedDesc.Flags) &
            ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateCommittedResource(
            pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState, effectiveClear, riidResource, ppvResource);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateCommittedResource(
            pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState, nullptr, riidResource, ppvResource);
        if (hr == E_OUTOFMEMORY && !retriedOom && TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = self->desktop->CreateCommittedResource(
                pHeapProperties, sanitizedHeapFlags, effectiveDesc, sanitizedInitialState, nullptr, riidResource, ppvResource);
        }
    }
    MaybeLogDeviceFatalFailure(self, "CreateCommittedResource", hr, callerAddr, retriedOom);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateHeapWithOomRecovery(
    ScarlettDevice* self,
    const D3D12_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    D3D12_HEAP_DESC sanitizedDesc{};
    const D3D12_HEAP_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        const D3D12_HEAP_FLAGS sanitizedFlags = pc_compat::SanitizeScarlettHeapFlags(pDesc->Flags);
        if (sanitizedFlags != pDesc->Flags) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Flags = sanitizedFlags;
            effectiveDesc = &sanitizedDesc;
        }
    }
    return CreateWithOomRetry(
        self, "CreateHeap", _ReturnAddress(),
        [&]() {
            if (ppvHeap) {
                *ppvHeap = nullptr;
            }
            return self->desktop->CreateHeap(effectiveDesc, riid, ppvHeap);
        });
}

HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateWithOomRecovery(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pDesc,
    REFIID riid,
    void** ppPipelineState)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sanitizedDesc{};
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        const D3D12_PIPELINE_STATE_FLAGS desktopFlags = TranslateScarlettPipelineStateFlags(pDesc->Flags);
        if (desktopFlags != pDesc->Flags) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Flags = desktopFlags;
            effectiveDesc = &sanitizedDesc;
        }
    }
    return CreateWithOomRetry(
        self, "CreateGraphicsPipelineState", _ReturnAddress(),
        [&]() {
            if (ppPipelineState) {
                *ppPipelineState = nullptr;
            }
            return self->desktop->CreateGraphicsPipelineState(effectiveDesc, riid, ppPipelineState);
        });
}

HRESULT STDMETHODCALLTYPE CreateQueryHeapSafe(
    ScarlettDevice* self,
    const D3D12_QUERY_HEAP_DESC* pDesc,
    REFIID riid,
    void** ppvHeap)
{
    D3D12_QUERY_HEAP_DESC sanitizedDesc{};
    const D3D12_QUERY_HEAP_DESC* effectiveDesc = pDesc;
    if (pDesc) {
        const D3D12_QUERY_HEAP_TYPE desktopType = TranslateScarlettQueryHeapType(pDesc->Type);
        if (desktopType != pDesc->Type) {
            sanitizedDesc = *pDesc;
            sanitizedDesc.Type = desktopType;
            effectiveDesc = &sanitizedDesc;
        }
    }
    return CreateWithOomRetry(
        self, "CreateQueryHeap", _ReturnAddress(),
        [&]() {
            if (ppvHeap) {
                *ppvHeap = nullptr;
            }
            return self->desktop->CreateQueryHeap(effectiveDesc, riid, ppvHeap);
        });
}

HRESULT STDMETHODCALLTYPE CreatePlacedResourceWithClear(
    ScarlettDevice* self,
    ID3D12Heap* pHeap,
    UINT64 HeapOffset,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    bool heapAllowsImplicitUav = false;
    if (pHeap != nullptr) {
        const D3D12_HEAP_DESC heapDesc = pHeap->GetDesc();
        heapAllowsImplicitUav =
            heapDesc.Properties.Type != D3D12_HEAP_TYPE_UPLOAD &&
            heapDesc.Properties.Type != D3D12_HEAP_TYPE_READBACK;
    }
    bool addedImplicitUav = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized,
        heapAllowsImplicitUav, &addedImplicitUav);
    const D3D12_RESOURCE_STATES sanitizedInitialState =
        pc_compat::SanitizeScarlettInitialResourceState(InitialState);
    HRESULT hr = self->desktop->CreatePlacedResource(
        pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreatePlacedResource(
            pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    }
    if (FAILED(hr) && addedImplicitUav && effectiveDesc == &sanitizedDesc) {
        sanitizedDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
            static_cast<UINT>(sanitizedDesc.Flags) &
            ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreatePlacedResource(
            pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreatePlacedResource(
            pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        if (hr == E_OUTOFMEMORY && !retriedOom && TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = self->desktop->CreatePlacedResource(
                pHeap, HeapOffset, effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        }
    }
    if (SUCCEEDED(hr) && ppvResource && *ppvResource && ScarlettGraphicsMockEnabled()) {
        ComPtr<ID3D12Resource> nativeRes;
        if (SUCCEEDED(static_cast<IUnknown*>(*ppvResource)->QueryInterface(
                IID_PPV_ARGS(nativeRes.GetAddressOf()))) && nativeRes) {
            const D3D12_RESOURCE_DESC nativeDesc = nativeRes->GetDesc();
            if ((nativeDesc.Flags &
                 (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                  D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0) {
                MarkScarlettClearResource(nativeRes.Get());
            }
            const D3D12_RESOURCE_DESC& requestedDesc = pDesc ? *pDesc : nativeDesc;
            const UINT64 backingBytes = ScarlettDevice::ComputeMockBackingBytes(
                *self->desktop.Get(), requestedDesc, nativeDesc);
            D3D12_HEAP_PROPERTIES nativeHeap{};
            bool isDefaultHeap = true;
            if (SUCCEEDED(nativeRes->GetHeapProperties(&nativeHeap, nullptr))) {
                if (nativeHeap.Type == D3D12_HEAP_TYPE_UPLOAD ||
                    nativeHeap.Type == D3D12_HEAP_TYPE_READBACK ||
                    (nativeHeap.Type == D3D12_HEAP_TYPE_CUSTOM &&
                     nativeHeap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE)) {
                    isDefaultHeap = false;
                }
            }
            pc_compat::ScarlettResourceDestroyHook destroyHook{};
            if (self->lifecycleState) {
                // Placed resources alias memory already owned by pHeap; pass 0 accountedBytes
                // so VRAM budget is not double-counted while destruction still purges caches.
                destroyHook = pc_compat::ScarlettResourceDestroyHook{
                    &ScarlettDevice::OnScarlettResourceDestroyed, self->lifecycleState, nullptr,
                    0ull, false};
            }
            void* wrapped = nullptr;
            if (SUCCEEDED(ScarlettDevice::WrapScarlettResource(
                    self, nativeRes.Get(), nullptr, backingBytes, riid, &wrapped,
                    &requestedDesc, isDefaultHeap, std::move(destroyHook))) &&
                wrapped) {
                static_cast<IUnknown*>(*ppvResource)->Release();
                *ppvResource = wrapped;
            }
        }
    }
    MaybeLogDeviceFatalFailure(self, "CreatePlacedResource", hr, callerAddr, retriedOom);
    return hr;
}

HRESULT STDMETHODCALLTYPE CreateReservedResourceWithClear(
    ScarlettDevice* self,
    const D3D12_RESOURCE_DESC* pDesc,
    D3D12_RESOURCE_STATES InitialState,
    const D3D12_CLEAR_VALUE* pOptimizedClearValue,
    REFIID riid,
    void** ppvResource)
{
    void* const callerAddr = _ReturnAddress();
    D3D12_RESOURCE_DESC sanitizedDesc{};
    const D3D12_RESOURCE_DESC* effectiveDesc = pDesc;
    D3D12_CLEAR_VALUE synthClear{};
    const D3D12_CLEAR_VALUE* effectiveClear = pOptimizedClearValue;
    bool synthesized = false;
    PrepareDesktopResourceDescAndClear(
        *self->desktop.Get(), pDesc, pOptimizedClearValue,
        sanitizedDesc, effectiveDesc, synthClear, effectiveClear, synthesized);
    const D3D12_RESOURCE_STATES sanitizedInitialState =
        pc_compat::SanitizeScarlettInitialResourceState(InitialState);
    HRESULT hr = self->desktop->CreateReservedResource(
        effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    bool retriedOom = false;
    if (hr == E_OUTOFMEMORY && TryReclaimVramOnOom(self)) [[unlikely]] {
        retriedOom = true;
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateReservedResource(
            effectiveDesc, sanitizedInitialState, effectiveClear, riid, ppvResource);
    }
    if (FAILED(hr) && synthesized) {
        if (ppvResource) {
            *ppvResource = nullptr;
        }
        hr = self->desktop->CreateReservedResource(
            effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        if (hr == E_OUTOFMEMORY && !retriedOom && TryReclaimVramOnOom(self)) [[unlikely]] {
            retriedOom = true;
            if (ppvResource) {
                *ppvResource = nullptr;
            }
            hr = self->desktop->CreateReservedResource(
                effectiveDesc, sanitizedInitialState, nullptr, riid, ppvResource);
        }
    }
    MaybeLogDeviceFatalFailure(self, "CreateReservedResource", hr, callerAddr, retriedOom);
    return hr;
}

// Scarlett slot 0x428 (ID3D12Device11::CreatePlacedResourceX1):
// GDKX 261000 signature takes D3D12_GPU_VIRTUAL_ADDRESS ResourceLocation,
// const D3D12_RESOURCE_DESC1* pDesc, D3D12_BARRIER_LAYOUT InitialLayout
// (Enhanced Barriers layout enum, NOT legacy D3D12_RESOURCE_STATES bitmask),
// and pOptimizedClearValue. Forward the leading D3D12_RESOURCE_DESC prefix and
// pOptimizedClearValue into ScarlettDevice::CreateUmaResource, normalize
// InitialLayout to desktop D3D12_BARRIER_LAYOUT / legacy D3D12_RESOURCE_STATES,
// and record the translated initial layout on the ScarlettResource proxy.
HRESULT STDMETHODCALLTYPE CreatePlacedResourceX1(
    void* device,
    D3D12_GPU_VIRTUAL_ADDRESS resourceLocation,
    const D3D12_RESOURCE_DESC1* desc1,
    D3D12_BARRIER_LAYOUT initialLayout,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Dimension) == offsetof(D3D12_RESOURCE_DESC, Dimension));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Alignment) == offsetof(D3D12_RESOURCE_DESC, Alignment));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Width) == offsetof(D3D12_RESOURCE_DESC, Width));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Height) == offsetof(D3D12_RESOURCE_DESC, Height));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, DepthOrArraySize) == offsetof(D3D12_RESOURCE_DESC, DepthOrArraySize));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, MipLevels) == offsetof(D3D12_RESOURCE_DESC, MipLevels));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Format) == offsetof(D3D12_RESOURCE_DESC, Format));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, SampleDesc) == offsetof(D3D12_RESOURCE_DESC, SampleDesc));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Layout) == offsetof(D3D12_RESOURCE_DESC, Layout));
    static_assert(offsetof(D3D12_RESOURCE_DESC1, Flags) == offsetof(D3D12_RESOURCE_DESC, Flags));

    const D3D12_BARRIER_LAYOUT desktopLayout =
        pc_compat::TranslateScarlettBarrierLayoutToDesktop(initialLayout);
    const D3D12_RESOURCE_STATES legacyInitialState =
        BarrierLayoutToLegacyResourceState(initialLayout);
    const auto* const titleAddress =
        reinterpret_cast<const void*>(static_cast<UINT_PTR>(resourceLocation));
    const auto* const baseDesc =
        desc1 ? reinterpret_cast<const D3D12_RESOURCE_DESC*>(desc1) : nullptr;
    const HRESULT hr = ScarlettDevice::CreateUmaResource(
        device, titleAddress, baseDesc, iid, out, "0x428", nullptr,
        optimizedClearValue);
    if (SUCCEEDED(hr) && out && *out) {
        if (auto* const sr = pc_compat::ScarlettResource::TryFromResource(
                static_cast<ID3D12Resource*>(*out))) {
            sr->SetInitialBarrierLayout(desktopLayout);
            sr->SetInitialLayoutLegacyState(legacyInitialState);
        }
    }
    return hr;
}

// Scarlett slot 0x160 (ID3D12Device::CreatePlacedResourceX):
// Legacy Xbox placed resource creation by GPU virtual address with D3D12_RESOURCE_STATES.
HRESULT STDMETHODCALLTYPE CreatePlacedResourceX0x160(
    void* device,
    D3D12_GPU_VIRTUAL_ADDRESS resourceLocation,
    const D3D12_RESOURCE_DESC* desc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    const auto* const titleAddress =
        reinterpret_cast<const void*>(static_cast<UINT_PTR>(resourceLocation));
    const HRESULT hr = ScarlettDevice::CreateUmaResource(
        device, titleAddress, desc, iid, out, "0x160", nullptr, optimizedClearValue);
    if (SUCCEEDED(hr) && out && *out) {
        if (auto* const sr = pc_compat::ScarlettResource::TryFromResource(
                static_cast<ID3D12Resource*>(*out))) {
            sr->SetInitialLayoutLegacyState(pc_compat::SanitizeScarlettInitialResourceState(initialState));
        }
    }
    return hr;
}

// Scarlett slot 0x1E0 (ID3D12Device::CreateGraphicsPipelineStateX):
// Xbox extended graphics PSO creation; forward base descriptor to OOM-safe builder.
HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineStateX0x1E0(
    ScarlettDevice* self,
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC* baseDesc,
    UINT numExtendedDescs,
    const void* extendedDescs,
    REFIID iid,
    void** out)
{
    static_cast<void>(numExtendedDescs);
    static_cast<void>(extendedDescs);
    return CreateGraphicsPipelineStateWithOomRecovery(self, baseDesc, iid, out);
}

// Scarlett slot 0x260 (ID3D12Device::CreateCommittedResourceX):
// Legacy Xbox committed resource creation; route display targets through 0x3F8 display path
// and standard resources through CreateCommittedResourceWithClear.
HRESULT STDMETHODCALLTYPE CreateCommittedResourceX0x260(
    ScarlettDevice* self,
    const D3D12_HEAP_PROPERTIES* heapProperties,
    D3D12_HEAP_FLAGS heapFlags,
    const D3D12_RESOURCE_DESC* desc,
    D3D12_RESOURCE_STATES initialState,
    const D3D12_CLEAR_VALUE* optimizedClearValue,
    REFIID iid,
    void** out)
{
    if ((static_cast<UINT>(heapFlags) & 0x8u) != 0u) {
        return ScarlettDevice::CreateCommittedResourceX(
            self, heapProperties, static_cast<UINT>(heapFlags), desc,
            static_cast<UINT>(initialState), optimizedClearValue,
            nullptr, 0u, nullptr, iid, out);
    }
    return CreateCommittedResourceWithClear(
        self, heapProperties, heapFlags, desc, initialState, optimizedClearValue, iid, out);
}

HRESULT STDMETHODCALLTYPE ScarlettCheckFeatureSupport(
    ScarlettDevice* self,
    D3D12_FEATURE feature,
    void* data,
    UINT size) noexcept
{
    if (!self || !self->desktop) {
        return E_FAIL;
    }
    if (!data) {
        return E_INVALIDARG;
    }

    const UINT featureId = static_cast<UINT>(feature);
    HRESULT hr = E_FAIL;

    if (feature == D3D12_FEATURE_D3D12_OPTIONS) {
        static_assert(sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS) == 60u);
        constexpr UINT kScarlettOptionsBytes = 64u;
        if (size == kScarlettOptionsBytes) {
            D3D12_FEATURE_DATA_D3D12_OPTIONS desktopOpts{};
            hr = self->desktop->CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS, &desktopOpts, sizeof(desktopOpts));
            if (SUCCEEDED(hr)) {
                UINT32 src[15]{};
                std::memcpy(src, &desktopOpts, sizeof(src));
                UINT32 dst[16]{};
                std::memcpy(dst, src, 11u * sizeof(UINT32));
                // Scarlett inserts a console-only DWORD at index 11 before CrossNodeSharingTier.
                dst[11] = 0u;
                std::memcpy(dst + 12, src + 11, 4u * sizeof(UINT32));
                std::memcpy(data, dst, sizeof(dst));
            }
        } else {
            hr = self->desktop->CheckFeatureSupport(feature, data, size);
        }
    } else if (feature == D3D12_FEATURE_FORMAT_SUPPORT &&
               size == sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT)) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS &&
               size == sizeof(D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS)) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_D3D12_OPTIONS12 &&
               size == sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS12)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 query{};
        hr = self->desktop->CheckFeatureSupport(feature, &query, sizeof(query));
        if (SUCCEEDED(hr)) {
            // The Scarlett barrier shim supports legacy barriers and UAV ordering only.
            query.EnhancedBarriersSupported = FALSE;
            std::memcpy(data, &query, sizeof(query));
        }
    } else if (feature == D3D12_FEATURE_FORMAT_INFO &&
               size == sizeof(D3D12_FEATURE_DATA_FORMAT_INFO)) {
        D3D12_FEATURE_DATA_FORMAT_INFO query{};
        std::memcpy(&query, data, sizeof(query));
        const DXGI_FORMAT origFmt = query.Format;
        query.Format = TranslateScarlettFormatToDesktop(origFmt, ScarlettFormatUse::DepthStencil);
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_INFO, &query, sizeof(query));
        query.Format = origFmt;
        std::memcpy(data, &query, sizeof(query));
    } else if (feature == D3D12_FEATURE_SHADER_MODEL &&
               size == sizeof(D3D12_FEATURE_DATA_SHADER_MODEL)) {
        D3D12_FEATURE_DATA_SHADER_MODEL query{};
        std::memcpy(&query, data, sizeof(query));
        const D3D_SHADER_MODEL requested = query.HighestShaderModel;
        hr = self->desktop->CheckFeatureSupport(
            D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
        if (hr == E_INVALIDARG) {
            static constexpr D3D_SHADER_MODEL kFallbackModels[] = {
                D3D_SHADER_MODEL_6_8,
                D3D_SHADER_MODEL_6_7,
                D3D_SHADER_MODEL_6_6,
                D3D_SHADER_MODEL_6_5,
                D3D_SHADER_MODEL_6_4,
                D3D_SHADER_MODEL_6_3,
                D3D_SHADER_MODEL_6_2,
                D3D_SHADER_MODEL_6_1,
                D3D_SHADER_MODEL_6_0,
                D3D_SHADER_MODEL_5_1,
            };
            for (const D3D_SHADER_MODEL candidate : kFallbackModels) {
                if (requested != D3D_SHADER_MODEL_NONE &&
                    static_cast<UINT>(candidate) > static_cast<UINT>(requested)) {
                    continue;
                }
                query.HighestShaderModel = candidate;
                hr = self->desktop->CheckFeatureSupport(
                    D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
                if (hr != E_INVALIDARG) {
                    break;
                }
            }
        }
        if (SUCCEEDED(hr)) {
            std::memcpy(data, &query, sizeof(query));
        }
    } else {
        hr = self->desktop->CheckFeatureSupport(feature, data, size);
    }

    if (FAILED(hr)) {
        static std::atomic<UINT> s_featureFailTrace{0u};
        const UINT traceIdx = s_featureFailTrace.fetch_add(1u, std::memory_order_relaxed);
        if (traceIdx < 32u) {
            pc_compat::Trace("[pc_compat] Scarlett CheckFeatureSupport feature=%u size=%u -> 0x%08lX",
                             featureId, size, static_cast<DWORD>(hr));
        }
    }
    return hr;
}

void STDMETHODCALLTYPE ScarlettGetCopyableFootprints(
    ScarlettDevice* self,
    const D3D12_RESOURCE_DESC* pResourceDesc,
    UINT FirstSubresource,
    UINT NumSubresources,
    UINT64 BaseOffset,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT* pLayouts,
    UINT* pNumRows,
    UINT64* pRowSizeInBytes,
    UINT64* pTotalBytes) noexcept
{
    if (!self || !self->desktop) {
        for (UINT i = 0u; i < NumSubresources; ++i) {
            if (pLayouts) {
                pLayouts[i] = {};
            }
            if (pNumRows) {
                pNumRows[i] = UINT_MAX;
            }
            if (pRowSizeInBytes) {
                pRowSizeInBytes[i] = UINT64_MAX;
            }
        }
        if (pTotalBytes) {
            *pTotalBytes = UINT64_MAX;
        }
        return;
    }
    if (!pResourceDesc || !ScarlettGraphicsMockEnabled()) {
        self->desktop->GetCopyableFootprints(
            pResourceDesc, FirstSubresource, NumSubresources, BaseOffset,
            pLayouts, pNumRows, pRowSizeInBytes, pTotalBytes);
        return;
    }

    D3D12_RESOURCE_DESC desktopDesc = *pResourceDesc;
    SanitizeScarlettResourceDescBase(desktopDesc);
    UINT64 totalBytes = 0ull;
    self->desktop->GetCopyableFootprints(
        &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
        pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);

    if (NumSubresources > 0u && totalBytes == UINT64_MAX) {
        if (desktopDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
            desktopDesc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) {
            desktopDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.Alignment != 0ull) {
            desktopDesc.Alignment = 0ull;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.SampleDesc.Count > 1u) {
            desktopDesc.SampleDesc = {1u, 0u};
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX && desktopDesc.Flags != D3D12_RESOURCE_FLAG_NONE) {
            desktopDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
            self->desktop->GetCopyableFootprints(
                &desktopDesc, FirstSubresource, NumSubresources, BaseOffset,
                pLayouts, pNumRows, pRowSizeInBytes, &totalBytes);
        }
        if (totalBytes == UINT64_MAX) {
            static std::atomic<UINT> s_footprintFailTrace{0u};
            const UINT traceIdx = s_footprintFailTrace.fetch_add(1u, std::memory_order_relaxed);
            if (traceIdx < 32u) {
                pc_compat::Trace(
                    "[pc_compat] Scarlett GetCopyableFootprints unsupported dim=%u w=%llu h=%u d=%u "
                    "mips=%u fmt=%u layout=0x%X flags=0x%X first=%u count=%u",
                    static_cast<UINT>(pResourceDesc->Dimension),
                    static_cast<unsigned long long>(pResourceDesc->Width),
                    pResourceDesc->Height,
                    static_cast<UINT>(pResourceDesc->DepthOrArraySize),
                    static_cast<UINT>(pResourceDesc->MipLevels),
                    static_cast<UINT>(pResourceDesc->Format),
                    static_cast<UINT>(pResourceDesc->Layout),
                    static_cast<UINT>(pResourceDesc->Flags),
                    FirstSubresource,
                    NumSubresources);
            }
        }
    }
    if (pTotalBytes) {
        *pTotalBytes = totalBytes;
    }
}

const auto kScarlettDeviceVTable = [] {
    std::array<FARPROC, 0x500 / sizeof(FARPROC) + 1> table{
        std::bit_cast<FARPROC>(&ScarlettDevice::QueryInterface),
        std::bit_cast<FARPROC>(&ScarlettDevice::AddRef),
        std::bit_cast<FARPROC>(&ScarlettDevice::Release),
        ScarlettEntry<&ID3D12Device::GetPrivateData>(),
        ScarlettEntry<&ID3D12Device::SetPrivateData>(),
        ScarlettEntry<&ID3D12Device::SetPrivateDataInterface>(),
        ScarlettEntry<&ID3D12Device::SetName>(),
        ScarlettEntry<&ID3D12Device::GetNodeCount>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandQueue),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandAllocator),
        std::bit_cast<FARPROC>(&CreateGraphicsPipelineStateWithOomRecovery),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateComputePipelineState),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandList),
        std::bit_cast<FARPROC>(&ScarlettCheckFeatureSupport),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateDescriptorHeap),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetDescriptorIncrementX),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateRootSignature),
        ScarlettDescriptorEntry<&ID3D12Device::CreateConstantBufferView, &pc_compat::ScarlettDescriptorBridge::CreateConstantBufferView>(),
        std::bit_cast<FARPROC>(&CreateShaderResourceViewFast),
        std::bit_cast<FARPROC>(&CreateUnorderedAccessViewFast),
        std::bit_cast<FARPROC>(&CreateRenderTargetViewSafe),
        std::bit_cast<FARPROC>(&CreateDepthStencilViewSafe),
        ScarlettDescriptorEntry<&ID3D12Device::CreateSampler, &pc_compat::ScarlettDescriptorBridge::CreateSampler>(),
        ScarlettDescriptorEntry<&ID3D12Device::CopyDescriptors, &pc_compat::ScarlettDescriptorBridge::CopyDescriptors>(),
        ScarlettDescriptorEntry<&ID3D12Device::CopyDescriptorsSimple, &pc_compat::ScarlettDescriptorBridge::CopyDescriptorsSimple>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetResourceAllocationInfo), // 0xC8
        std::bit_cast<FARPROC>(&ScarlettDevice::GetCustomHeapProperties), // 0xD0
        std::bit_cast<FARPROC>(&CreateCommittedResourceWithClear),
        std::bit_cast<FARPROC>(&CreateHeapWithOomRecovery),
        std::bit_cast<FARPROC>(&CreatePlacedResourceWithClear),
        std::bit_cast<FARPROC>(&CreateReservedResourceWithClear),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateSharedHandle),
        ScarlettEntry<&ID3D12Device::OpenSharedHandle>(),
        ScarlettEntry<&ID3D12Device::OpenSharedHandleByName>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::MakeResident),
        std::bit_cast<FARPROC>(&ScarlettDevice::Evict),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateFenceX),
        ScarlettEntry<&ID3D12Device::GetDeviceRemovedReason>(),
        std::bit_cast<FARPROC>(&ScarlettGetCopyableFootprints),
        std::bit_cast<FARPROC>(&CreateQueryHeapSafe),
        ScarlettEntry<&ID3D12Device::SetStablePowerState>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandSignature),
        ScarlettEntry<&ID3D12Device::GetResourceTiling>(),
        std::bit_cast<FARPROC>(&ScarlettDevice::GetAdapterLuid),
    };
    table[0x160 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreatePlacedResourceX0x160);
    table[0x180 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandQueueX);
    table[0x1B8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateDerivedGraphicsPipelineX);
    table[0x1C8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::DeserializeGraphicsPipelineStateX);
    table[0x1E0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreateGraphicsPipelineStateX0x1E0);
    table[0x1F0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateComputePipelineStateX);
    table[0x218 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::DeserializeComputePipelineStateX);
    if (ScarlettGraphicsMockEnabled()) {
        table[0x1E8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteSamplerX);
        table[0xC0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::FlushDescriptorWritesX);
        table[0x230 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteShaderResourceViewX);
        table[0x238 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WriteUnorderedAccessViewX);
    }
    table[0x248 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommandListX);
    table[0x250 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::RegisterAddressRangeX);
    table[0x260 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreateCommittedResourceX0x260);
    table[0x270 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::SetFrameIntervalX);
    table[0x278 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::ScheduleFrameEventX);
    table[0x280 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::WaitFrameEventX);
    table[0x288 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::GetFrameEventsX);
    table[0x2B0 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateGraphicsStreamX);
    table[0x360 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::GetResourceAllocationInfoX);
    table[0x3F8 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&ScarlettDevice::CreateCommittedResourceX);
    table[0x428 / sizeof(FARPROC)] = std::bit_cast<FARPROC>(&CreatePlacedResourceX1);
    FillNullVtableSlots<ScarlettDevice>(table);
    return table;
}();

} // namespace

const FARPROC* GetScarlettDeviceVTable() noexcept
{
    return kScarlettDeviceVTable.data();
}

} // namespace pc_compat::d3d12_internal
