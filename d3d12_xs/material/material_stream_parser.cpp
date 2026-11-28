#include "scarlett_stream_parser.h"
#include "../scarlett_sha256.h"

#include <climits>
#include <cstring>

namespace pc_compat {

namespace {

static_assert(sizeof(D3D12_BLEND_DESC) == 0x148u);
static_assert(sizeof(D3D12_RASTERIZER_DESC) == 0x2Cu);
static_assert(sizeof(D3D12_DEPTH_STENCIL_DESC1) == 0x38u);
static_assert(sizeof(DXGI_SAMPLE_DESC) == 0x08u);
static_assert(sizeof(D3D12_INPUT_LAYOUT_DESC) == 0x10u);
static_assert(sizeof(D3D12_SHADER_BYTECODE) == 0x10u);

constexpr SIZE_T kOffRootSigTag        = 0x000u;
constexpr SIZE_T kOffRootSigPtr        = 0x008u;
constexpr SIZE_T kOffVsTag             = 0x010u;
constexpr SIZE_T kOffVsBytecode        = 0x018u;
constexpr SIZE_T kOffPsTag             = 0x028u;
constexpr SIZE_T kOffPsBytecode        = 0x030u;
constexpr SIZE_T kOffDsTag             = 0x040u;
constexpr SIZE_T kOffDsBytecode        = 0x048u;
constexpr SIZE_T kOffHsTag             = 0x058u;
constexpr SIZE_T kOffHsBytecode        = 0x060u;
constexpr SIZE_T kOffGsTag             = 0x070u;
constexpr SIZE_T kOffGsBytecode        = 0x078u;
constexpr SIZE_T kOffBlendTag          = 0x088u;
constexpr SIZE_T kOffBlendDesc         = 0x08Cu;
constexpr SIZE_T kOffSampleMaskTag     = 0x1D8u;
constexpr SIZE_T kOffSampleMaskVal     = 0x1DCu;
constexpr SIZE_T kOffRasterizerTag     = 0x1E0u;
constexpr SIZE_T kOffRasterizerDesc    = 0x1E4u;
constexpr SIZE_T kOffDepthStencil1Tag  = 0x210u;
constexpr SIZE_T kOffDepthStencil1Desc = 0x214u;
constexpr SIZE_T kOffSampleDescTag     = 0x250u;
constexpr SIZE_T kOffSampleDescVal     = 0x254u;
constexpr SIZE_T kOffInputLayoutTag    = 0x260u;
constexpr SIZE_T kOffInputLayoutDesc   = 0x268u;
constexpr SIZE_T kOffTopologyTag       = 0x278u;
constexpr SIZE_T kOffTopologyVal       = 0x27Cu;
constexpr SIZE_T kOffRtvFormatsTag     = 0x280u;
constexpr SIZE_T kOffRtvFormatsArr     = 0x284u;
constexpr SIZE_T kOffNumRenderTargets  = 0x2A4u;
constexpr SIZE_T kOffDsvFormatTag      = 0x2A8u;
constexpr SIZE_T kOffDsvFormatVal      = 0x2ACu;

template <typename T>
inline void ReadPod(const uint8_t* base, SIZE_T offset, T& out) noexcept
{
    std::memcpy(&out, base + offset, sizeof(T));
}

} // namespace

ShaderBytecodeInfo InspectShaderBytecode(const D3D12_SHADER_BYTECODE& bytecode) noexcept
{
    ShaderBytecodeInfo info{};
    if (!bytecode.pShaderBytecode || bytecode.BytecodeLength == 0u) {
        info.container = BytecodeContainerKind::Empty;
        return info;
    }

    const auto* bytes = static_cast<const uint8_t*>(bytecode.pShaderBytecode);
    info.byteLength = bytecode.BytecodeLength;
    info.sha256 = ComputeSha256Array(bytes, bytecode.BytecodeLength);

    constexpr size_t kDxbcHeaderBytes = 32u;
    if (bytecode.BytecodeLength < kDxbcHeaderBytes || std::memcmp(bytes, "DXBC", 4u) != 0) {
        info.container = BytecodeContainerKind::OpaqueOrNonDesktop;
        return info;
    }

    auto readU32 = [bytes](size_t offset) noexcept -> uint32_t {
        uint32_t value = 0u;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };

    const size_t containerSize = readU32(24u);
    const size_t chunkCount = readU32(28u);
    if (containerSize < kDxbcHeaderBytes || containerSize > bytecode.BytecodeLength ||
        chunkCount > (containerSize - kDxbcHeaderBytes) / sizeof(uint32_t)) {
        info.container = BytecodeContainerKind::OpaqueOrNonDesktop;
        return info;
    }

    bool foundDesktopDxil = false;
    bool foundStrippedNobc = false;
    bool foundDxbcCode = false;
    for (size_t i = 0; i < chunkCount; ++i) {
        const size_t chunkOffset = readU32(kDxbcHeaderBytes + i * sizeof(uint32_t));
        if (chunkOffset > containerSize - 8u) {
            continue;
        }
        const uint32_t chunkSize = readU32(chunkOffset + 4u);
        if (chunkSize > containerSize - (chunkOffset + 8u)) {
            continue;
        }
        const uint8_t* tag = bytes + chunkOffset;
        if (std::memcmp(tag, "DXIL", 4u) == 0 || std::memcmp(tag, "ILDB", 4u) == 0) {
            if (chunkSize >= 24u) {
                const uint32_t dxilMagic = readU32(chunkOffset + 16u);
                const uint32_t bitcodeOffset = readU32(chunkOffset + 24u);
                const uint32_t bitcodeSize = readU32(chunkOffset + 28u);
                if (dxilMagic == 0x4C495844u &&
                    bitcodeOffset <= chunkSize - 8u &&
                    bitcodeSize <= (chunkSize - 8u) - bitcodeOffset) {
                    const uint8_t* bc = bytes + chunkOffset + 16u + bitcodeOffset;
                    if (bitcodeSize == 4u && std::memcmp(bc, "NOBC", 4u) == 0) {
                        foundStrippedNobc = true;
                        info.isStrippedNobc = true;
                    } else if (bitcodeSize >= 4u &&
                               bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xC0u && bc[3] == 0xDEu) {
                        foundDesktopDxil = true;
                        info.hasDxilBitcode = true;
                    } else {
                        foundStrippedNobc = true;
                    }
                } else {
                    foundStrippedNobc = true;
                }
            } else {
                foundStrippedNobc = true;
            }
        } else if (std::memcmp(tag, "SHEX", 4u) == 0 || std::memcmp(tag, "SHDR", 4u) == 0) {
            foundDxbcCode = true;
        } else if (std::memcmp(tag, "HASH", 4u) == 0 && chunkSize >= 20u) {
            info.hasDxbcHashChunk = true;
            std::memcpy(info.dxbcHash.data(), bytes + chunkOffset + 12u, info.dxbcHash.size());
        } else if (std::memcmp(tag, "PRIV", 4u) == 0) {
            info.hasPrivChunk = true;
        }
    }

    if (foundDesktopDxil) {
        info.container = BytecodeContainerKind::Dxil;
    } else if (foundStrippedNobc) {
        info.container = BytecodeContainerKind::StrippedConsoleDxilNobc;
    } else if (foundDxbcCode) {
        info.container = BytecodeContainerKind::Dxbc;
    } else {
        info.container = BytecodeContainerKind::OpaqueOrNonDesktop;
    }
    return info;
}

ParsedScarlettGraphicsStream ParseScarlettGraphicsPipelineStream(
    const D3D12_PIPELINE_STATE_STREAM_DESC& stream) noexcept
{
    ParsedScarlettGraphicsStream parsed{};
    if (!stream.pPipelineStateSubobjectStream || stream.SizeInBytes != kScarlettGraphicsStreamSizeBytes) {
        parsed.parseStatus = E_INVALIDARG;
        return parsed;
    }

    const auto* bytes = static_cast<const uint8_t*>(stream.pPipelineStateSubobjectStream);
    UINT rootTag = UINT_MAX, vsTag = UINT_MAX, psTag = UINT_MAX, dsTag = UINT_MAX;
    UINT hsTag = UINT_MAX, gsTag = UINT_MAX, blendTag = UINT_MAX, sampleMaskTag = UINT_MAX;
    UINT rasterTag = UINT_MAX, ds1Tag = UINT_MAX, sampleDescTag = UINT_MAX, ilTag = UINT_MAX;
    UINT topoTag = UINT_MAX, rtvTag = UINT_MAX, dsvTag = UINT_MAX;

    ReadPod(bytes, kOffRootSigTag, rootTag);
    ReadPod(bytes, kOffVsTag, vsTag);
    ReadPod(bytes, kOffPsTag, psTag);
    ReadPod(bytes, kOffDsTag, dsTag);
    ReadPod(bytes, kOffHsTag, hsTag);
    ReadPod(bytes, kOffGsTag, gsTag);
    ReadPod(bytes, kOffBlendTag, blendTag);
    ReadPod(bytes, kOffSampleMaskTag, sampleMaskTag);
    ReadPod(bytes, kOffRasterizerTag, rasterTag);
    ReadPod(bytes, kOffDepthStencil1Tag, ds1Tag);
    ReadPod(bytes, kOffSampleDescTag, sampleDescTag);
    ReadPod(bytes, kOffInputLayoutTag, ilTag);
    ReadPod(bytes, kOffTopologyTag, topoTag);
    ReadPod(bytes, kOffRtvFormatsTag, rtvTag);
    ReadPod(bytes, kOffDsvFormatTag, dsvTag);

    const bool isMeshShader = (vsTag == kScarlettGraphicsStreamMeshTag);
    const bool hasAmplificationTag = (hsTag == kScarlettGraphicsStreamAmplificationTag);
    const bool validVsOrMs = (vsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS) || isMeshShader;
    const bool validHsOrAs = (hsTag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS) ||
                             (isMeshShader && hasAmplificationTag);
    const bool validDs1OrDs = (ds1Tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) ||
                              (ds1Tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL);

    if (rootTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE ||
        !validVsOrMs ||
        psTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS ||
        dsTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS ||
        !validHsOrAs ||
        gsTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS ||
        blendTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND ||
        sampleMaskTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK ||
        rasterTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER ||
        !validDs1OrDs ||
        sampleDescTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC ||
        ilTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT ||
        topoTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY ||
        rtvTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS ||
        dsvTag != D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT) {
        parsed.parseStatus = DXGI_ERROR_UNSUPPORTED;
        return parsed;
    }

    auto& desc = parsed.graphicsDesc;
    ReadPod(bytes, kOffRootSigPtr, desc.pRootSignature);
    ReadPod(bytes, kOffVsBytecode, desc.VS);
    ReadPod(bytes, kOffPsBytecode, desc.PS);
    ReadPod(bytes, kOffDsBytecode, desc.DS);
    ReadPod(bytes, kOffHsBytecode, desc.HS);
    ReadPod(bytes, kOffGsBytecode, desc.GS);
    ReadPod(bytes, kOffBlendDesc, desc.BlendState);
    ReadPod(bytes, kOffSampleMaskVal, desc.SampleMask);
    ReadPod(bytes, kOffRasterizerDesc, desc.RasterizerState);
    if (ds1Tag == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1) {
        ReadPod(bytes, kOffDepthStencil1Desc, parsed.depthStencil1);
        std::memcpy(&desc.DepthStencilState, &parsed.depthStencil1, sizeof(D3D12_DEPTH_STENCIL_DESC));
        parsed.depthBoundsTestEnable = (parsed.depthStencil1.DepthBoundsTestEnable != FALSE);
    } else {
        ReadPod(bytes, kOffDepthStencil1Desc, desc.DepthStencilState);
        parsed.depthStencil1 = {};
        std::memcpy(&parsed.depthStencil1, &desc.DepthStencilState, sizeof(D3D12_DEPTH_STENCIL_DESC));
        parsed.depthBoundsTestEnable = false;
    }
    ReadPod(bytes, kOffSampleDescVal, desc.SampleDesc);
    ReadPod(bytes, kOffInputLayoutDesc, desc.InputLayout);
    ReadPod(bytes, kOffTopologyVal, desc.PrimitiveTopologyType);
    ReadPod(bytes, kOffRtvFormatsArr, desc.RTVFormats);
    ReadPod(bytes, kOffNumRenderTargets, desc.NumRenderTargets);
    ReadPod(bytes, kOffDsvFormatVal, desc.DSVFormat);

    if (desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        parsed.parseStatus = E_INVALIDARG;
        return parsed;
    }

    parsed.isMeshShader = isMeshShader;
    parsed.isAmplificationShader = hasAmplificationTag && desc.HS.BytecodeLength != 0u;
    parsed.hasUnsupportedStages =
        parsed.isMeshShader ||
        parsed.isAmplificationShader ||
        desc.DS.BytecodeLength != 0u ||
        desc.HS.BytecodeLength != 0u ||
        desc.GS.BytecodeLength != 0u;

    parsed.vsInfo = InspectShaderBytecode(desc.VS);
    parsed.psInfo = InspectShaderBytecode(desc.PS);
    parsed.parseStatus = S_OK;
    return parsed;
}

} // namespace pc_compat