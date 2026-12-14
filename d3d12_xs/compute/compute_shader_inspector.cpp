#include "compute_internal.h"

#include <cstring>
#include <string>
#include <vector>

namespace pc_compat {
namespace compute_detail {

// A console DXIL part may carry an XDAT directory in place of desktop
// bitcode. Recognize the native entry before the LLVM parser. This checks
// the envelope only; it does not certify any native instruction or binding.
ComputeBytecodeFormat InspectNativeDirectory(std::span<const uint8_t> part, NativePayload* single) noexcept
{
    constexpr size_t directory = 24, first = directory + 12, entryBytes = 12;
    constexpr auto invalid = ComputeBytecodeFormat::InvalidNativeDirectory;
    if (part.size() < directory + 4 || std::memcmp(part.data() + directory, "XDAT", 4) != 0)
        return ComputeBytecodeFormat::UnknownContainer;
    uint32_t count = 0;
    if (!compute_detail::ReadPod(part, directory + 4, count) || count > 64 ||
        part.size() < first + entryBytes * count) return invalid;
    bool native = false;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = first + i * entryBytes;
        uint32_t kind = 0, offset = 0, size = 0;
        compute_detail::ReadPod(part, at, kind);
        compute_detail::ReadPod(part, at + 4, offset);
        compute_detail::ReadPod(part, at + 8, size);
        // All entries share the part-relative offset/size fields. Reject a
        // range outside the part even for entries this reader does not
        // consume; the XBCH size and header minimums remain native-only.
        if (!compute_detail::ContainsRange(part.size(), offset, size)) return invalid;
        if (kind != 0x0du) continue;
        if (offset < first + count * entryBytes || size < 24) return invalid;
        const auto blob = part.subspan(offset, size);
        uint32_t version = 0;
        uint64_t packed = 0, unpacked = 0;
        if (std::memcmp(blob.data(), "XBCH", 4) != 0 ||
            !compute_detail::ReadPod(blob, 4, version) || version != 3 ||
            !compute_detail::ReadPod(blob, 8, packed) || !packed || packed > size - 24 ||
            !compute_detail::ReadPod(blob, 16, unpacked) || !unpacked || unpacked > (16u << 20))
            return invalid;
        // Compute has a single executable. Never silently pick one variant,
        // and reject a packed length that does not fill the entry, whether
        // or not the caller requested the payload location.
        if (native || packed != size - 24) return invalid;
        if (single) *single = {offset + 24ull, static_cast<size_t>(packed), static_cast<size_t>(unpacked)};
        native = true;
    }
    return native ? ComputeBytecodeFormat::ScarlettNativeProgram : invalid;
}

} // namespace compute_detail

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
        info.format = compute_detail::InspectNativeDirectory(chunks.dxilChunk);
        if (info.format != ComputeBytecodeFormat::UnknownContainer) return info;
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
        const bool isDesktopTriple = targetTriple == "dxil-ms-dx";
        info.format = isXboxTriple ? ComputeBytecodeFormat::ScarlettDxil
            : isDesktopTriple ? ComputeBytecodeFormat::DesktopDxil
                              : ComputeBytecodeFormat::UnknownContainer;

        if (bitcodeParsed && chunks.acccChunk.empty()) {
            if (!xboxIntrinsics.empty()) {
                info.disposition = ComputeTranslationDisposition::UnsupportedScarlettIntrinsics;
            } else if (isDesktopTriple) {
                info.disposition = ComputeTranslationDisposition::NativeDesktopPassthrough;
            }
        }
        return info;
    }

    if (!chunks.acccChunk.empty()) {
        info.format = ComputeBytecodeFormat::ConsoleMicrocode;
        return info;
    }

    if (!chunks.shexChunk.empty()) {
        info.format = ComputeBytecodeFormat::DesktopDxbc;
        info.disposition = ComputeTranslationDisposition::NativeDesktopPassthrough;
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
