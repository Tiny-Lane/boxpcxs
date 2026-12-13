#include "scarlett_compute_translation.h"
#include "compute/compute_internal.h"

#include <cstdint>
#include <new>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

void AttachComputePsv0PrivateData(void* createdObj, const ComputePsv0Counts& psv0) noexcept
{
    if (!createdObj || !psv0.parsed) {
        return;
    }
    ComPtr<ID3D12Object> d3dObj;
    if (SUCCEEDED(static_cast<IUnknown*>(createdObj)->QueryInterface(IID_PPV_ARGS(d3dObj.GetAddressOf()))) && d3dObj) {
        static_cast<void>(d3dObj->SetPrivateData(
            kScarlettComputePsv0PrivateDataGuid,
            static_cast<UINT>(sizeof(ComputePsv0Counts)),
            &psv0));
    }
}

} // namespace

bool ParseComputeShaderPsv0Counts(
    const D3D12_SHADER_BYTECODE& bytecode,
    ComputePsv0Counts& outCounts) noexcept
{
    if (!bytecode.pShaderBytecode) {
        outCounts = {};
        return false;
    }
    return translated_shader_cache::ParseShaderPsv0Counts(
        {static_cast<const uint8_t*>(bytecode.pShaderBytecode), bytecode.BytecodeLength}, outCounts);
}

HRESULT CreateTranslatedComputePipelineState(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    const ComputeTranslationOptions& options,
    REFIID iid,
    void** outPipelineState,
    ComputeTranslationResult* outResult)
{
    if (!outPipelineState) {
        return E_POINTER;
    }
    *outPipelineState = nullptr;
    if (outResult) {
        *outResult = {};
    }
    if (!device || !original.CS.pShaderBytecode || original.CS.BytecodeLength == 0u) {
        return E_INVALIDARG;
    }

    ComputeTranslationResult result{};
    try {
        result.inspection = InspectComputeShader(original.CS);
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    ParseComputeShaderPsv0Counts(original.CS, result.inspection.psv0);

    auto emitResult = [&]() {
        if (outPipelineState && *outPipelineState && result.inspection.psv0.parsed) {
            AttachComputePsv0PrivateData(*outPipelineState, result.inspection.psv0);
        }
        if (outResult) {
            *outResult = std::move(result);
        }
    };

    // Only identified desktop shader bytecode may reach the native device.
    if (result.inspection.disposition != ComputeTranslationDisposition::NativeDesktopPassthrough) {
        emitResult();
        return DXGI_ERROR_UNSUPPORTED;
    }

    ComPtr<ID3D12RootSignature> synthesizedRoot;
    D3D12_COMPUTE_PIPELINE_STATE_DESC working = original;
    std::span<const unsigned char> effectiveRsSpan;
    if (!working.pRootSignature && result.inspection.hasEmbeddedRootSignature) {
        const HRESULT rsHr = SanitizeEmbeddedRootSignature(
            original.CS, device, IID_PPV_ARGS(&synthesizedRoot));
        if (FAILED(rsHr)) {
            emitResult();
            return rsHr;
        }
        working.pRootSignature = synthesizedRoot.Get();
        result.synthesizedRootSignature = true;
        const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(
            std::span<const unsigned char>(
                static_cast<const unsigned char*>(original.CS.pShaderBytecode),
                original.CS.BytecodeLength));
        if (chunks.valid && chunks.rts0Chunk.size() >= 24u) {
            effectiveRsSpan = chunks.rts0Chunk;
        }
    } else if (working.pRootSignature &&
               options.serializedRootSignature &&
               options.serializedRootSignatureSize >= 24u) {
        effectiveRsSpan = std::span<const unsigned char>(
            static_cast<const unsigned char*>(options.serializedRootSignature),
            options.serializedRootSignatureSize);
    }

    if (!working.pRootSignature ||
        (!effectiveRsSpan.empty() &&
         !compute_detail::ValidateComputeShaderMatchesSerializedRootSignature(effectiveRsSpan, working.CS))) {
        emitResult();
        return DXGI_ERROR_UNSUPPORTED;
    }

    working.CachedPSO = {};
    const HRESULT hr = device->CreateComputePipelineState(&working, iid, outPipelineState);
    emitResult();
    return hr;
}

} // namespace pc_compat
