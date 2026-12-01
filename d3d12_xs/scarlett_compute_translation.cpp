#include "scarlett_compute_translation.h"
#include "compute/compute_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

bool ParsePsv0ChunkCounts(
    std::span<const unsigned char> psv0,
    ComputePsv0Counts& outCounts) noexcept
{
    outCounts = {};
    UINT32 rtSize = 0u;
    if (!compute_detail::ReadPod(psv0, 0u, rtSize) ||
        !compute_detail::ContainsRange(psv0.size(), 4u, rtSize)) {
        return false;
    }
    // PSVRuntimeInfo2 (>= 48 bytes) carries compute thread-group dimensions at offsets 36..47.
    if (rtSize >= 48u) {
        uint8_t stage = 0u;
        uint32_t tx = 0u;
        uint32_t ty = 0u;
        uint32_t tz = 0u;
        if (compute_detail::ReadPod(psv0, 4u + 24u, stage) &&
            stage == static_cast<uint8_t>(translated_shader_cache::Stage::Compute) &&
            compute_detail::ReadPod(psv0, 4u + 36u, tx) &&
            compute_detail::ReadPod(psv0, 4u + 40u, ty) &&
            compute_detail::ReadPod(psv0, 4u + 44u, tz) &&
            tx > 0u && ty > 0u && tz > 0u) {
            outCounts.threadGroupDimensions = {tx, ty, tz};
        }
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!compute_detail::ReadPod(psv0, pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        outCounts.parsed = true;
        return true;
    }
    UINT32 bindSize = 0u;
    if (!compute_detail::ReadPod(psv0, pos, bindSize) || bindSize < 16u || resCount > 256u) {
        return false;
    }
    pos += 4u;
    if (!compute_detail::ContainsRange(psv0.size(), pos, static_cast<UINT64>(resCount) * bindSize)) {
        return false;
    }
    for (UINT32 i = 0u; i < resCount; ++i) {
        UINT32 resType = 0u;
        UINT32 space = 0u;
        UINT32 lower = 0u;
        UINT32 upper = 0u;
        if (!compute_detail::ReadPod(psv0, pos + 0u, resType) ||
            !compute_detail::ReadPod(psv0, pos + 4u, space) ||
            !compute_detail::ReadPod(psv0, pos + 8u, lower) ||
            !compute_detail::ReadPod(psv0, pos + 12u, upper)) {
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
    const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(buf);
    if (!chunks.valid) {
        return false;
    }
    auto findPsv0 = [&](const auto& parsed) noexcept -> std::span<const unsigned char> {
        if constexpr (requires { parsed.psv0Chunk; }) {
            return parsed.psv0Chunk;
        } else {
            (void)parsed;
            constexpr UINT32 kFourCcPsv0 = 0x30565350u; // 'PSV0'
            UINT32 totalSize = 0u;
            UINT32 chunkCount = 0u;
            if (!compute_detail::ReadPod(buf, 24u, totalSize) ||
                !compute_detail::ReadPod(buf, 28u, chunkCount)) {
                return {};
            }
            const std::span<const unsigned char> container = buf.subspan(0u, totalSize);
            for (UINT32 i = 0u; i < chunkCount; ++i) {
                UINT32 chunkOff = 0u;
                UINT32 fourCc = 0u;
                UINT32 chunkSize = 0u;
                if (!compute_detail::ReadPod(container, 32u + static_cast<size_t>(i) * 4u, chunkOff) ||
                    !compute_detail::ReadPod(container, chunkOff, fourCc) ||
                    !compute_detail::ReadPod(container, static_cast<size_t>(chunkOff) + 4u, chunkSize)) {
                    return {};
                }
                const size_t payloadOff = static_cast<size_t>(chunkOff) + 8u;
                if (fourCc == kFourCcPsv0 &&
                    compute_detail::ContainsRange(container.size(), payloadOff, chunkSize)) {
                    return container.subspan(payloadOff, chunkSize);
                }
            }
            return {};
        }
    };
    const std::span<const unsigned char> psv0Chunk = findPsv0(chunks);
    if (psv0Chunk.empty()) {
        return false;
    }
    return ParsePsv0ChunkCounts(psv0Chunk, outCounts);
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
        if (!compute_detail::ReadPod(blob, off + 20u, version) ||
            !compute_detail::ReadPod(blob, off + 24u, totalSize) ||
            !compute_detail::ReadPod(blob, off + 28u, chunkCount) ||
            version != 1u || totalSize < 32u || !compute_detail::ContainsRange(blob.size(), off, totalSize) ||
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
            options.rejectFeatureMask, options.pipelineLibraryHooks);
        if (packHr == S_OK && *outPipelineState &&
            result.translatedRootSignature && result.translatedComputePlan) {
            result.usedTranslatedShaderCache = true;
            result.synthesizedRootSignature = true;
            emitResult();
            return S_OK;
        }
    }

    // 2. Native Desktop DXBC/DXIL passthrough (e.g., FSR / internal PC compute shaders).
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
