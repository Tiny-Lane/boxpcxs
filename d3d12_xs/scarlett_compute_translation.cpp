#include "scarlett_compute_translation.h"
#include "compute/compute_internal.h"
#include "translated/translated_pipeline_library.h"
#include "translated/translated_root_signature_cache.h"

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
    std::span<const uint8_t> registeredRoot,
    REFIID iid,
    void** outPipelineState,
    ComputeTranslationResult& result,
    translated_shader_cache::TranslatedPipelineLibrary* library,
    const translated_shader_cache::DxilBytecode& translated)
try {
    if (!outPipelineState) {
        return E_POINTER;
    }
    *outPipelineState = nullptr;
    result.synthesizedRootSignature = false;
    if (!device || !original.CS.pShaderBytecode || original.CS.BytecodeLength == 0u) {
        return E_INVALIDARG;
    }

    // A translated program needs its original registered root and validated
    // host code. Never forward its XDAT container to the desktop device.
    if (result.inspection.disposition == ComputeTranslationDisposition::TranslatedNativeCompute) {
        if (registeredRoot.size() < 24 || !original.pRootSignature || translated.empty() ||
            translated.data() != original.CS.pShaderBytecode || translated.size() != original.CS.BytecodeLength)
            return DXGI_ERROR_UNSUPPORTED;
    } else if (result.inspection.disposition != ComputeTranslationDisposition::NativeDesktopPassthrough) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    ComPtr<ID3D12RootSignature> synthesizedRoot;
    D3D12_COMPUTE_PIPELINE_STATE_DESC working = original;
    std::span<const unsigned char> effectiveRsSpan;
    if (!working.pRootSignature && result.inspection.hasEmbeddedRootSignature) {
        const HRESULT rsHr = SanitizeEmbeddedRootSignature(
            original.CS, device, IID_PPV_ARGS(&synthesizedRoot));
        if (FAILED(rsHr)) {
            return rsHr;
        }
        working.pRootSignature = synthesizedRoot.Get();
        result.synthesizedRootSignature = true;
    }
    // Keep the caller-owned root registration alive through creation. If
    // absent, borrow RTS0 from the same validated container for this call.
    if (registeredRoot.size() >= 24u) {
        effectiveRsSpan = registeredRoot;
    } else if (result.inspection.hasEmbeddedRootSignature) {
        const auto chunks = compute_detail::ParseDxbcContainer({
            static_cast<const unsigned char*>(original.CS.pShaderBytecode), original.CS.BytecodeLength});
        if (!chunks.valid || chunks.rts0Chunk.size() < 24u) return E_INVALIDARG;
        effectiveRsSpan = chunks.rts0Chunk;
    }

    bool staticSamplers = false;
    if (!working.pRootSignature ||
        (!effectiveRsSpan.empty() &&
         !compute_detail::ValidateComputeShaderMatchesSerializedRootSignature(effectiveRsSpan, working.CS, &staticSamplers))) {
        return DXGI_ERROR_UNSUPPORTED;
    }

    working.CachedPSO = {};
    // The prepared descriptor represents only default flags and node mask.
    // Preserve non-default driver requests exactly on the direct path.
    HRESULT hr = S_FALSE;
    if (library && !translated.empty() && !working.NodeMask && !working.Flags) {
        using namespace translated_shader_cache;
        TranslatedShaderRecord stage{};
        stage.dxil = translated;
        const StageSynthesisInput stages[]{{&stage, D3D12_SHADER_VISIBILITY_ALL}};
        const auto id = HostPipelineIdentity(registeredRoot.data(), registeredRoot.size(), stages);
        PreparedComputePso prepared{};
        prepared.rootSignature = working.pRootSignature;
        prepared.dxil = translated;
        prepared.cacheKey = BuildUnifiedComputePsoCacheKey(id, staticSamplers, working.pRootSignature, false);
        prepared.descFingerprint = TranslatedPipelineLibrary::FingerprintComputeDesc(working);
        ComPtr<ID3D12PipelineState> pso;
        bool dedup = false;
        hr = TryLoadPreparedComputePso(library, prepared, pso, dedup);
        if (hr == S_FALSE)
            hr = CompileAndStorePreparedComputePso(device, library, prepared, true, pso);
        if (FAILED(hr) || !pso) return FAILED(hr) ? hr : E_FAIL;
        hr = pso->QueryInterface(iid, outPipelineState);
    } else {
        hr = device->CreateComputePipelineState(&working, iid, outPipelineState);
    }
    if (SUCCEEDED(hr)) AttachComputePsv0PrivateData(*outPipelineState, result.inspection.psv0);
    return hr;
} catch (const std::bad_alloc&) {
    return E_OUTOFMEMORY;
}

} // namespace pc_compat
