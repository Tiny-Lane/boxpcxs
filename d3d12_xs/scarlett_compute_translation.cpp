#include "scarlett_compute_translation.h"
#include "compute/compute_internal.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

constexpr UINT32 kFourCcPsv0 = 0x30565350u; // 'PSV0'
constexpr UINT32 kFourCcRts0 = 0x30535452u; // 'RTS0'

template <class T>
bool ReadPodChecked(std::span<const unsigned char> data, size_t offset, T& out) noexcept
{
    if (offset > data.size() || sizeof(T) > data.size() - offset) {
        return false;
    }
    std::memcpy(&out, data.data() + offset, sizeof(T));
    return true;
}

bool ParsePsv0ChunkCounts(
    std::span<const unsigned char> psv0,
    ComputePsv0Counts& outCounts) noexcept
{
    outCounts = {};
    UINT32 rtSize = 0u;
    if (!ReadPodChecked(psv0, 0u, rtSize) || rtSize > psv0.size() - 4u) {
        return false;
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!ReadPodChecked(psv0, pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        outCounts.parsed = true;
        return true;
    }
    UINT32 bindSize = 0u;
    if (!ReadPodChecked(psv0, pos, bindSize) || bindSize < 16u || resCount > 256u) {
        return false;
    }
    pos += 4u;
    for (UINT32 i = 0u; i < resCount; ++i) {
        UINT32 resType = 0u;
        UINT32 space = 0u;
        UINT32 lower = 0u;
        UINT32 upper = 0u;
        if (!ReadPodChecked(psv0, pos + 0u, resType) ||
            !ReadPodChecked(psv0, pos + 4u, space) ||
            !ReadPodChecked(psv0, pos + 8u, lower) ||
            !ReadPodChecked(psv0, pos + 12u, upper)) {
            outCounts = {};
            return false;
        }
        pos += bindSize;
        (void)space;

        const uint32_t slotCount = (upper >= lower && upper != 0xFFFFFFFFu)
            ? (std::min)(upper - lower + 1u, 64u)
            : 1u;

        switch (resType) {
        case 1u:
            outCounts.samplerCount += slotCount;
            break;
        case 2u:
            outCounts.cbvCount += slotCount;
            break;
        case 3u:
        case 4u:
        case 5u:
        case 10u:
        case 11u:
            outCounts.srvCount += slotCount;
            break;
        case 6u:
        case 7u:
        case 8u:
        case 9u:
            outCounts.uavCount += slotCount;
            break;
        default:
            continue;
        }
        outCounts.totalResources += slotCount;
    }
    outCounts.parsed = true;
    return true;
}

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

bool ExtractEmbeddedRts0Span(
    const D3D12_SHADER_BYTECODE& bytecode,
    std::span<const unsigned char>& outRts0) noexcept
{
    outRts0 = {};
    if (!bytecode.pShaderBytecode || bytecode.BytecodeLength < 32u) {
        return false;
    }
    const std::span<const unsigned char> buf(
        static_cast<const unsigned char*>(bytecode.pShaderBytecode),
        bytecode.BytecodeLength);
    if (std::memcmp(buf.data(), "DXBC", 4u) != 0) {
        return false;
    }
    UINT32 version = 0u;
    UINT32 totalSize = 0u;
    UINT32 chunkCount = 0u;
    if (!ReadPodChecked(buf, 20u, version) ||
        !ReadPodChecked(buf, 24u, totalSize) ||
        !ReadPodChecked(buf, 28u, chunkCount) ||
        version != 1u || totalSize < 32u || totalSize > buf.size() ||
        chunkCount == 0u || chunkCount > 64u) {
        return false;
    }
    const std::span<const unsigned char> container = buf.subspan(0u, totalSize);
    for (UINT32 i = 0u; i < chunkCount; ++i) {
        UINT32 chunkOff = 0u;
        if (!ReadPodChecked(container, 32u + static_cast<size_t>(i) * 4u, chunkOff)) {
            return false;
        }
        UINT32 fourCc = 0u;
        UINT32 chunkSize = 0u;
        if (!ReadPodChecked(container, chunkOff, fourCc) ||
            !ReadPodChecked(container, static_cast<size_t>(chunkOff) + 4u, chunkSize)) {
            return false;
        }
        const size_t payloadOff = static_cast<size_t>(chunkOff) + 8u;
        if (payloadOff > container.size() || chunkSize > container.size() - payloadOff) {
            return false;
        }
        if (fourCc == kFourCcRts0 && chunkSize >= 24u) {
            outRts0 = container.subspan(payloadOff, chunkSize);
            return true;
        }
    }
    return false;
}

} // namespace

bool ParseComputeShaderPsv0Counts(
    const D3D12_SHADER_BYTECODE& bytecode,
    ComputePsv0Counts& outCounts) noexcept
{
    outCounts = {};
    if (!bytecode.pShaderBytecode || bytecode.BytecodeLength < 32u) {
        return false;
    }
    const std::span<const unsigned char> buf(
        static_cast<const unsigned char*>(bytecode.pShaderBytecode),
        bytecode.BytecodeLength);
    if (std::memcmp(buf.data(), "DXBC", 4u) != 0) {
        return false;
    }
    UINT32 version = 0u;
    UINT32 totalSize = 0u;
    UINT32 chunkCount = 0u;
    if (!ReadPodChecked(buf, 20u, version) ||
        !ReadPodChecked(buf, 24u, totalSize) ||
        !ReadPodChecked(buf, 28u, chunkCount) ||
        version != 1u || totalSize < 32u || totalSize > buf.size() ||
        chunkCount == 0u || chunkCount > 64u) {
        return false;
    }
    const std::span<const unsigned char> container = buf.subspan(0u, totalSize);
    for (UINT32 i = 0u; i < chunkCount; ++i) {
        UINT32 chunkOff = 0u;
        if (!ReadPodChecked(container, 32u + static_cast<size_t>(i) * 4u, chunkOff)) {
            return false;
        }
        UINT32 fourCc = 0u;
        UINT32 chunkSize = 0u;
        if (!ReadPodChecked(container, chunkOff, fourCc) ||
            !ReadPodChecked(container, static_cast<size_t>(chunkOff) + 4u, chunkSize)) {
            return false;
        }
        const size_t payloadOff = static_cast<size_t>(chunkOff) + 8u;
        if (payloadOff > container.size() || chunkSize > container.size() - payloadOff) {
            return false;
        }
        if (fourCc == kFourCcPsv0) {
            return ParsePsv0ChunkCounts(container.subspan(payloadOff, chunkSize), outCounts);
        }
    }
    return false;
}

bool FindEmbeddedDxbcComputeContainer(
    std::span<const unsigned char> blob,
    size_t& outOffset,
    size_t& outSize,
    ComputeShaderInspection& outInspection)
{
    outOffset = 0u;
    outSize = 0u;
    outInspection = {};
    if (blob.size() < 32u) {
        return false;
    }
    const size_t maxScanOffset = (std::min)(blob.size() - 32u, size_t{4096u});
    for (size_t off = 0u; off <= maxScanOffset; off += 4u) {
        if (std::memcmp(blob.data() + off, "DXBC", 4u) != 0) {
            continue;
        }
        UINT32 version = 0u;
        UINT32 totalSize = 0u;
        UINT32 chunkCount = 0u;
        if (!ReadPodChecked(blob, off + 20u, version) ||
            !ReadPodChecked(blob, off + 24u, totalSize) ||
            !ReadPodChecked(blob, off + 28u, chunkCount) ||
            version != 1u || totalSize < 32u || totalSize > blob.size() - off ||
            chunkCount == 0u || chunkCount > 64u) {
            continue;
        }
        const D3D12_SHADER_BYTECODE bytecode{blob.data() + off, totalSize};
        ComputeShaderInspection info = InspectComputeShader(bytecode);
        if (info.hasValidDxbcHeader) {
            ParseComputeShaderPsv0Counts(bytecode, info.psv0);
            outOffset = off;
            outSize = totalSize;
            outInspection = std::move(info);
            return true;
        }
    }
    return false;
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
    result.inspection = InspectComputeShader(original.CS);
    ParseComputeShaderPsv0Counts(original.CS, result.inspection.psv0);

    auto emitResult = [&]() {
        if (outPipelineState && *outPipelineState && result.inspection.psv0.parsed) {
            AttachComputePsv0PrivateData(*outPipelineState, result.inspection.psv0);
        }
        if (outResult) {
            *outResult = std::move(result);
        }
    };

    // 1. Try PCSH v2 translated shader pack first for console shaders.
    auto& packCache = translated_shader_cache::PackCache::DefaultInstance();
    if (packCache.IsLoaded() &&
        result.inspection.disposition != ComputeTranslationDisposition::NativeDesktopPassthrough) {
        const HRESULT packHr = packCache.TryCreateComputePipeline(
            device, original.CS, iid, outPipelineState,
            result.translatedRootSignature, result.translatedComputePlan,
            translated_shader_cache::kRejectFeatureMaskWithStrides);
        if (packHr == S_OK && *outPipelineState &&
            result.translatedRootSignature && result.translatedComputePlan) {
            result.usedReplacement = true;
            result.usedTranslatedShaderCache = true;
            result.synthesizedRootSignature = true;
            emitResult();
            return S_OK;
        }
    }

    // 2. Native Desktop DXBC/DXIL passthrough (e.g., FSR / internal PC compute shaders).
    ComPtr<ID3D12RootSignature> synthesizedRoot;
    D3D12_COMPUTE_PIPELINE_STATE_DESC working = original;
    if (!working.pRootSignature && result.inspection.hasEmbeddedRootSignature) {
        const HRESULT rsHr = SanitizeEmbeddedRootSignature(
            original.CS, device, IID_PPV_ARGS(&synthesizedRoot));
        if (FAILED(rsHr)) {
            emitResult();
            return rsHr;
        }
        working.pRootSignature = synthesizedRoot.Get();
        working.CachedPSO = {};
        result.synthesizedRootSignature = true;
    }

    if (!working.pRootSignature) {
        emitResult();
        return DXGI_ERROR_UNSUPPORTED;
    }

    std::span<const unsigned char> embeddedRts0;
    std::span<const unsigned char> effectiveRsSpan;
    if (result.synthesizedRootSignature) {
        if (ExtractEmbeddedRts0Span(original.CS, embeddedRts0)) {
            effectiveRsSpan = embeddedRts0;
        }
    } else if (original.pRootSignature &&
               options.serializedRootSignature &&
               options.serializedRootSignatureSize >= 24u) {
        effectiveRsSpan = std::span<const unsigned char>(
            static_cast<const unsigned char*>(options.serializedRootSignature),
            options.serializedRootSignatureSize);
    }

    if (result.inspection.disposition == ComputeTranslationDisposition::NativeDesktopPassthrough) {
        const bool rsOk = effectiveRsSpan.empty() ||
            compute_detail::ValidateComputeShaderMatchesSerializedRootSignature(effectiveRsSpan, working.CS);
        if (rsOk) {
            working.CachedPSO = {};
            const HRESULT hr = device->CreateComputePipelineState(&working, iid, outPipelineState);
            emitResult();
            return hr;
        }
    }

    emitResult();
    return DXGI_ERROR_UNSUPPORTED;
}

HRESULT CreateGenericComputeReplacement(
    ID3D12Device* device,
    const D3D12_COMPUTE_PIPELINE_STATE_DESC& original,
    REFIID iid,
    void** outPipelineState)
{
    if (!outPipelineState) {
        return E_POINTER;
    }
    *outPipelineState = nullptr;
    if (!device || !original.pRootSignature) {
        return E_INVALIDARG;
    }
    struct CompiledNoOp {
        HRESULT status = E_FAIL;
        std::vector<uint8_t> bytecode;
    };
    static const CompiledNoOp s_noop = []() {
        CompiledNoOp out{};
        HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!compiler) {
            out.status = HRESULT_FROM_WIN32(GetLastError());
            return out;
        }
        const auto fn = reinterpret_cast<pD3DCompile>(GetProcAddress(compiler, "D3DCompile"));
        if (!fn) {
            out.status = HRESULT_FROM_WIN32(GetLastError());
            return out;
        }
        constexpr char kSrc[] = "[numthreads(1, 1, 1)] void main() {}";
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errs;
        out.status = fn(kSrc, sizeof(kSrc) - 1u, nullptr, nullptr, nullptr, "main", "cs_5_0",
                        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0u,
                        code.GetAddressOf(), errs.GetAddressOf());
        if (SUCCEEDED(out.status) && code && code->GetBufferPointer() && code->GetBufferSize() > 0u) {
            out.bytecode.resize(code->GetBufferSize());
            std::memcpy(out.bytecode.data(), code->GetBufferPointer(), code->GetBufferSize());
        }
        return out;
    }();
    if (FAILED(s_noop.status) || s_noop.bytecode.empty()) {
        return FAILED(s_noop.status) ? s_noop.status : E_FAIL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = original.pRootSignature;
    desc.CS = {s_noop.bytecode.data(), s_noop.bytecode.size()};
    desc.NodeMask = original.NodeMask;
    desc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    return device->CreateComputePipelineState(&desc, iid, outPipelineState);
}

} // namespace pc_compat
