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
#include <string>
#include <string_view>
#include <vector>

namespace pc_compat {

enum class ComputeBytecodeFormat {
    Invalid,
    DesktopDxbc,
    DesktopDxil,
    ScarlettDxil,
    ConsoleMicrocode,
    UnknownContainer,
};

enum class VerifiedComputeKernel {
    None,
    BvhLeafRehydration,
    BvhBox16Rehydration,
    BvhBox32Rehydration,
    BvhDecompressHeader,
    PrefixSum64,
    PrefixSum128,
    PrefixSum256,
    PrefixSum512,
    PrefixSum1024,
    PrefixSum2048,
    PrefixSum4096,
    ReconstructedDropIn,
    ReconstructedExtended,
    RpfRuntimeBridge,
};

enum class ComputeTranslationDisposition {
    NativeDesktopPassthrough,
    PortableScarlettDxilPassthrough,
    DropInVerifiedReplacement,
    ExtendedBindingVerifiedReplacement,
    UnsupportedScarlettIntrinsics,
    UnsupportedConsoleMicrocode,
};

struct ComputePsv0Counts {
    bool parsed = false;
    uint32_t cbvCount = 0u;
    uint32_t srvCount = 0u;
    uint32_t uavCount = 0u;
    uint32_t samplerCount = 0u;
    uint32_t totalResources = 0u;
};

// {6C7A3D17-29C4-4D2B-A9E4-5F8A9C1E0B73}
inline constexpr GUID kScarlettComputePsv0PrivateDataGuid = {
    0x6c7a3d17u, 0x29c4u, 0x4d2bu,
    {0xa9u, 0xe4u, 0x5fu, 0x8au, 0x9cu, 0x1eu, 0x0bu, 0x73u}};

struct ComputeShaderInspection {
    ComputeBytecodeFormat format = ComputeBytecodeFormat::Invalid;
    ComputeTranslationDisposition disposition = ComputeTranslationDisposition::UnsupportedConsoleMicrocode;
    VerifiedComputeKernel verifiedKernel = VerifiedComputeKernel::None;

    bool hasValidDxbcHeader = false;
    bool hasHashChunk = false;
    std::array<unsigned char, 16> shaderHash{};

    bool hasEmbeddedRootSignature = false;
    UINT embeddedRootSignatureFlags = 0u;
    bool embeddedRootSignatureHasXboxFlags = false;

    UINT64 shaderFeatureFlags = 0ull;
    UINT programType = 0u;
    UINT shaderModelMajor = 0u;
    UINT shaderModelMinor = 0u;

    bool bitcodeParsed = false;
    std::string targetTriple;
    std::vector<std::string> xboxIntrinsics;

    bool requiresExtendedBindings = false;
    const char* reconstructedShaderName = nullptr;
    ComputePsv0Counts psv0{};
};

struct ComputeTranslationOptions {
    const void* serializedRootSignature = nullptr;
    size_t serializedRootSignatureSize = 0u;
    const uint8_t* rootSignatureSha256 = nullptr;
    uint64_t callerRva = 0ull;
};

struct ComputeTranslationResult {
    ComputeShaderInspection inspection;
    bool usedReplacement = false;
    bool usedTranslatedShaderCache = false;
    bool synthesizedRootSignature = false;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> translatedRootSignature;
    std::shared_ptr<const translated_shader_cache::TranslatedComputePlan> translatedComputePlan;
};

ComputeShaderInspection InspectComputeShader(const D3D12_SHADER_BYTECODE& bytecode);

bool ParseComputeShaderPsv0Counts(
    const D3D12_SHADER_BYTECODE& bytecode,
    ComputePsv0Counts& outCounts) noexcept;

bool FindEmbeddedDxbcComputeContainer(
    std::span<const unsigned char> blob,
    size_t& outOffset,
    size_t& outSize,
    ComputeShaderInspection& outInspection);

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

HRESULT CreateGenericComputeReplacement(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    REFIID iid,
    void** outPipelineState);

} // namespace pc_compat
