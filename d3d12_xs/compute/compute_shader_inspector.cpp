#include "compute_internal.h"

#include <cstring>
#include <string>
#include <vector>

namespace pc_compat {
namespace {

ComputeShaderInspection Inspect(const D3D12_SHADER_BYTECODE& bytecode, bool classifyDxil)
{
    ComputeShaderInspection info{};
    if (!bytecode.pShaderBytecode || bytecode.BytecodeLength < 32u) {
        return info;
    }

    const auto bytes = std::span<const unsigned char>(
        static_cast<const unsigned char*>(bytecode.pShaderBytecode),
        bytecode.BytecodeLength);
    const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(bytes);
    if (!chunks.valid) {
        return info;
    }
    info.hasValidDxbcHeader = true;

    if (chunks.hashChunk.size() == 20u) {
        info.hasHashChunk = true;
        std::memcpy(info.shaderHash.data(), chunks.hashChunk.data() + 4u, 16u);
    }

    info.hasEmbeddedRootSignature = chunks.rts0Chunk.size() >= 24u;

    if (!chunks.dxilChunk.empty()) {
        info.guestThreadGroupDimensions =
            compute_detail::ParseGuestComputePsv0ThreadGroupDimensions(chunks.psv0Chunk);
        if (!classifyDxil) {
            info.format = ComputeBytecodeFormat::UnknownContainer;
            return info;
        }
        bool bitcodeParsed = false;
        std::string targetTriple;
        std::vector<std::string> xboxIntrinsics;
        if (chunks.dxilChunk.size() >= 24u) {
            UINT dxilMagic = 0u;
            UINT bitcodeOffset = 0u;
            UINT bitcodeSize = 0u;
            if (compute_detail::ReadPod(chunks.dxilChunk, 8u, dxilMagic) &&
                compute_detail::ReadPod(chunks.dxilChunk, 16u, bitcodeOffset) &&
                compute_detail::ReadPod(chunks.dxilChunk, 20u, bitcodeSize) &&
                dxilMagic == 0x4C495844u &&
                compute_detail::ContainsRange(chunks.dxilChunk.size(), 8ull + bitcodeOffset, bitcodeSize)) {
                const auto bitcode = chunks.dxilChunk.subspan(8u + bitcodeOffset, bitcodeSize);
                bitcodeParsed = compute_detail::ParseLlvm37Bitcode(bitcode, targetTriple, xboxIntrinsics);
            }
        }

        const bool isXboxTriple = targetTriple.starts_with("dxil-ms-xb");
        info.format = isXboxTriple ? ComputeBytecodeFormat::ScarlettDxil : ComputeBytecodeFormat::DesktopDxil;

        if (!bitcodeParsed) {
            info.disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        } else if (!xboxIntrinsics.empty()) {
            info.disposition = ComputeTranslationDisposition::UnsupportedScarlettIntrinsics;
        } else if (isXboxTriple) {
            info.disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        } else {
            info.disposition = ComputeTranslationDisposition::NativeDesktopPassthrough;
        }
        return info;
    }

    if (!chunks.shexChunk.empty()) {
        info.format = ComputeBytecodeFormat::DesktopDxbc;
        info.disposition = ComputeTranslationDisposition::NativeDesktopPassthrough;
        return info;
    }

    if (!chunks.acccChunk.empty()) {
        info.format = ComputeBytecodeFormat::ConsoleMicrocode;
        info.disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        return info;
    }

    info.format = ComputeBytecodeFormat::UnknownContainer;
    info.disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
    return info;
}

} // namespace

ComputeShaderInspection InspectComputeShader(const D3D12_SHADER_BYTECODE& bytecode)
{
    return Inspect(bytecode, true);
}

ComputeShaderInspection InspectComputeShaderContainer(const D3D12_SHADER_BYTECODE& bytecode) noexcept
{
    return Inspect(bytecode, false);
}

} // namespace pc_compat
