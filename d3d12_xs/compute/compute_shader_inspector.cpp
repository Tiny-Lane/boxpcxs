#include "compute_internal.h"

#include <array>
#include <cstring>

namespace pc_compat {

ComputeShaderInspection InspectComputeShader(const D3D12_SHADER_BYTECODE& bytecode)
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

    if (chunks.sfi0Chunk.size() >= 8u) {
        compute_detail::ReadPod(chunks.sfi0Chunk, 0u, info.shaderFeatureFlags);
    }

    if (chunks.rts0Chunk.size() >= 24u) {
        info.hasEmbeddedRootSignature = true;
        compute_detail::ReadPod(chunks.rts0Chunk, 20u, info.embeddedRootSignatureFlags);
        info.embeddedRootSignatureHasXboxFlags =
            (info.embeddedRootSignatureFlags & ~D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK) != 0u;
    }

    if (!chunks.dxilChunk.empty()) {
        if (chunks.dxilChunk.size() >= 24u) {
            UINT programVersion = 0u;
            UINT dxilMagic = 0u;
            UINT bitcodeOffset = 0u;
            UINT bitcodeSize = 0u;
            if (compute_detail::ReadPod(chunks.dxilChunk, 0u, programVersion) &&
                compute_detail::ReadPod(chunks.dxilChunk, 8u, dxilMagic) &&
                compute_detail::ReadPod(chunks.dxilChunk, 16u, bitcodeOffset) &&
                compute_detail::ReadPod(chunks.dxilChunk, 20u, bitcodeSize) &&
                dxilMagic == 0x4C495844u) {
                info.programType = (programVersion >> 16u) & 0xFFFFu;
                info.shaderModelMajor = (programVersion >> 4u) & 0xFu;
                info.shaderModelMinor = programVersion & 0xFu;
                if (compute_detail::ContainsRange(chunks.dxilChunk.size(), 8ull + bitcodeOffset, bitcodeSize)) {
                    const auto bitcode = chunks.dxilChunk.subspan(8u + bitcodeOffset, bitcodeSize);
                    info.bitcodeParsed = compute_detail::ParseLlvm37Bitcode(
                        bitcode, info.targetTriple, info.xboxIntrinsics);
                }
            }
        }

        const bool isXboxTriple = info.targetTriple.starts_with("dxil-ms-xb");
        info.format = isXboxTriple ? ComputeBytecodeFormat::ScarlettDxil : ComputeBytecodeFormat::DesktopDxil;

        if (!info.bitcodeParsed) {
            info.disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
        } else if (!info.xboxIntrinsics.empty()) {
            info.disposition = ComputeTranslationDisposition::UnsupportedScarlettIntrinsics;
        } else if (isXboxTriple) {
            info.disposition = ComputeTranslationDisposition::PortableScarlettDxilPassthrough;
        } else {
            info.disposition = ComputeTranslationDisposition::NativeDesktopPassthrough;
        }
        return info;
    }

    if (!chunks.shexChunk.empty()) {
        UINT versionToken = 0u;
        if (compute_detail::ReadPod(chunks.shexChunk, 0u, versionToken)) {
            info.programType = (versionToken >> 16u) & 0xFFFFu;
            info.shaderModelMajor = (versionToken >> 4u) & 0xFu;
            info.shaderModelMinor = versionToken & 0xFu;
        }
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

} // namespace pc_compat