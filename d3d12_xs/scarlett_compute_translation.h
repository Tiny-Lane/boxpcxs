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

#include "d3d12_xs_abi.h"
#include "scarlett_translated_shader_cache.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace pc_compat {

enum class ComputeBytecodeFormat {
    Invalid,
    DesktopDxbc,
    DesktopDxil,
    ScarlettDxil,
    ConsoleMicrocode,
    UnknownContainer,
};

enum class ComputeTranslationDisposition {
    NativeDesktopPassthrough,
    UnsupportedScarlettIntrinsics = 4,
    UnsupportedConsoleMicrocode,
};

// {6C7A3D17-29C4-4D2B-A9E4-5F8A9C1E0B73}
inline constexpr GUID kScarlettComputePsv0PrivateDataGuid = {
    0x6c7a3d17u, 0x29c4u, 0x4d2bu,
    {0xa9u, 0xe4u, 0x5fu, 0x8au, 0x9cu, 0x1eu, 0x0bu, 0x73u}};

namespace compute_detail {

// Only the original console declaration may scale Xbox thread dimensions.
inline std::array<UINT, 3> ParseGuestComputePsv0ThreadGroupDimensions(
    std::span<const uint8_t> psv0) noexcept
{
    const auto dims = translated_shader_cache::detail::ParseComputePsv0ThreadGroupDimensions(psv0);
    if (dims[0] > D3D12_CS_THREAD_GROUP_MAX_X ||
        dims[1] > D3D12_CS_THREAD_GROUP_MAX_Y ||
        dims[2] > D3D12_CS_THREAD_GROUP_MAX_Z ||
        dims[0] * dims[1] * dims[2] > D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP) {
        return {};
    }
    return {dims[0], dims[1], dims[2]};
}

} // namespace compute_detail

struct ComputeShaderInspection {
    ComputeBytecodeFormat format = ComputeBytecodeFormat::Invalid;
    ComputeTranslationDisposition disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;

    bool hasValidDxbcHeader = false;
    bool hasHashChunk = false;
    std::array<unsigned char, 16> shaderHash{};

    bool hasEmbeddedRootSignature = false;
    std::array<UINT, 3> guestThreadGroupDimensions{};
    ComputePsv0Counts psv0{};
};

struct ComputeTranslationOptions {
    const void* serializedRootSignature = nullptr;
    size_t serializedRootSignatureSize = 0u;
    const uint8_t* rootSignatureSha256 = nullptr;
    uint64_t callerRva = 0ull;
    uint32_t rejectFeatureMask = translated_shader_cache::kRejectFeatureMaskWithStrides;
};

struct ComputeTranslationResult {
    ComputeShaderInspection inspection;
    bool usedTranslatedShaderCache = false;
    bool synthesizedRootSignature = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> translatedRootSignature;
    std::shared_ptr<const translated_shader_cache::TranslatedComputePlan> translatedComputePlan;
};

ComputeShaderInspection InspectComputeShader(const D3D12_SHADER_BYTECODE& bytecode);
// Reads container metadata (including the guest HASH chunk) for an exact
// PCSH hit. DXIL target classification is only needed for native fallback.
ComputeShaderInspection InspectComputeShaderContainer(const D3D12_SHADER_BYTECODE& bytecode) noexcept;

bool ParseComputeShaderPsv0Counts(
    const D3D12_SHADER_BYTECODE& bytecode,
    ComputePsv0Counts& outCounts) noexcept;

HRESULT SanitizeEmbeddedRootSignature(
    const D3D12_SHADER_BYTECODE& bytecode,
    ID3D12Device* device,
    REFIID iid,
    void** outRootSignature);

HRESULT CreateTranslatedComputePipelineState(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    const ComputeTranslationOptions& options,
    REFIID iid,
    void** outPipelineState,
    ComputeTranslationResult* outResult = nullptr);

} // namespace pc_compat
