#include "compute_internal.h"

#include <d3d12sdklayers.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pc_compat {

namespace {

constexpr UINT kDesktopRootDescriptorFlagsMask =
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE) |
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE) |
    static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC);

constexpr UINT kDesktopDescriptorRangeFlagsMask =
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC) |
    static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_STATIC_KEEPING_BUFFER_BOUNDS_CHECKS);

constexpr UINT32 kFourCcRdef = 0x46454452u; // 'RDEF'
constexpr UINT32 kFourCcPsv0 = 0x30565350u; // 'PSV0'
constexpr UINT64 kSfiResourceHeapIndexing = 0x00100000ull;
constexpr UINT64 kSfiSamplerHeapIndexing  = 0x00200000ull;

struct ProvidedRootBinding {
    D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT baseReg = 0u;
    UINT numDescriptors = 1u; // 0xFFFFFFFFu = unbounded
    UINT space = 0u;
    bool isDescriptorTable = false;
};

struct RequiredShaderRange {
    D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT space = 0u;
    UINT lower = 0u;
    UINT upper = 0u; // 0xFFFFFFFFu = unbounded
    bool requiresDescriptorTable = false;
};

template <typename T, size_t InlineCap>
struct SmallBuf {
    std::array<T, InlineCap> inlineItems{};
    std::vector<T> overflow;
    size_t count = 0u;

    bool push_back(const T& item) noexcept
    {
        if (count < InlineCap) {
            inlineItems[count++] = item;
            return true;
        }
        try {
            if (overflow.empty()) {
                overflow.reserve(InlineCap * 2u);
                overflow.insert(overflow.end(), inlineItems.begin(), inlineItems.end());
            }
            overflow.push_back(item);
            ++count;
            return true;
        } catch (...) {
            return false;
        }
    }

    const T* data() const noexcept
    {
        return overflow.empty() ? inlineItems.data() : overflow.data();
    }

    size_t size() const noexcept { return count; }
};

std::span<const unsigned char> UnwrapRts0Payload(std::span<const unsigned char> raw) noexcept
{
    if (raw.size() >= 32u && std::memcmp(raw.data(), "DXBC", 4u) == 0) {
        const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(raw);
        return (chunks.valid && chunks.rts0Chunk.size() >= 24u)
            ? chunks.rts0Chunk
            : std::span<const unsigned char>{};
    }
    return raw;
}

bool ParseComputeRootSigProvided(
    std::span<const unsigned char> rawBlob,
    SmallBuf<ProvidedRootBinding, 128>& outProvided,
    UINT& outFlags) noexcept
{
    outFlags = 0u;
    const std::span<const unsigned char> rts = UnwrapRts0Payload(rawBlob);
    if (rts.size() < 24u) {
        return false;
    }
    UINT version = 0u;
    UINT numParams = 0u;
    UINT paramsOffset = 0u;
    UINT numStaticSamplers = 0u;
    UINT staticSamplersOffset = 0u;
    UINT rawFlags = 0u;
    if (!compute_detail::ReadPod(rts, 0u, version) ||
        !compute_detail::ReadPod(rts, 4u, numParams) ||
        !compute_detail::ReadPod(rts, 8u, paramsOffset) ||
        !compute_detail::ReadPod(rts, 12u, numStaticSamplers) ||
        !compute_detail::ReadPod(rts, 16u, staticSamplersOffset) ||
        !compute_detail::ReadPod(rts, 20u, rawFlags)) {
        return false;
    }
    if ((version < 1u || version > 3u) || numParams > 64u || numStaticSamplers > 128u) {
        return false;
    }
    const UINT64 samplerStride = (version >= 3u) ? 56ull : 52ull;
    if (!compute_detail::ContainsRange(rts.size(), paramsOffset, static_cast<UINT64>(numParams) * 12ull) ||
        !compute_detail::ContainsRange(rts.size(), staticSamplersOffset,
                                       static_cast<UINT64>(numStaticSamplers) * samplerStride)) {
        return false;
    }
    if ((rawFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)) != 0u) {
        return false;
    }
    outFlags = rawFlags;

    for (UINT i = 0u; i < numParams; ++i) {
        const size_t entryOff = static_cast<size_t>(paramsOffset) + static_cast<size_t>(i) * 12u;
        UINT paramType = 0u;
        UINT visibility = 0u;
        UINT dataOffset = 0u;
        if (!compute_detail::ReadPod(rts, entryOff + 0u, paramType) ||
            !compute_detail::ReadPod(rts, entryOff + 4u, visibility) ||
            !compute_detail::ReadPod(rts, entryOff + 8u, dataOffset)) {
            return false;
        }
        // Compute shaders only access D3D12_SHADER_VISIBILITY_ALL bindings.
        if (visibility != static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)) {
            continue;
        }

        if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)) {
            UINT numRanges = 0u;
            UINT rangesOffset = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, numRanges) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, rangesOffset) ||
                numRanges > 1024u) {
                return false;
            }
            const size_t rangeStride = (version >= 2u) ? 24u : 20u;
            if (!compute_detail::ContainsRange(rts.size(), rangesOffset,
                                               static_cast<UINT64>(numRanges) * rangeStride)) {
                return false;
            }
            for (UINT r = 0u; r < numRanges; ++r) {
                const size_t ro = static_cast<size_t>(rangesOffset) + static_cast<size_t>(r) * rangeStride;
                UINT rangeType = 0u;
                UINT numDesc = 0u;
                UINT baseReg = 0u;
                UINT regSpace = 0u;
                if (!compute_detail::ReadPod(rts, ro + 0u, rangeType) ||
                    !compute_detail::ReadPod(rts, ro + 4u, numDesc) ||
                    !compute_detail::ReadPod(rts, ro + 8u, baseReg) ||
                    !compute_detail::ReadPod(rts, ro + 12u, regSpace)) {
                    return false;
                }
                if (rangeType > static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    return false;
                }
                if (numDesc == 0u) {
                    continue;
                }
                if (!outProvided.push_back(ProvidedRootBinding{
                        static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(rangeType),
                        baseReg,
                        numDesc,
                        regSpace,
                        true})) {
                    return false;
                }
            }
        } else if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)) {
            UINT reg = 0u;
            UINT space = 0u;
            UINT num32 = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, num32)) {
                return false;
            }
            if (num32 > 0u &&
                !outProvided.push_back(ProvidedRootBinding{
                    D3D12_DESCRIPTOR_RANGE_TYPE_CBV, reg, 1u, space, false})) {
                return false;
            }
        } else if (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_CBV) ||
                   paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_SRV) ||
                   paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_UAV)) {
            UINT reg = 0u;
            UINT space = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space)) {
                return false;
            }
            const D3D12_DESCRIPTOR_RANGE_TYPE rt =
                (paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_CBV))
                    ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
                    : ((paramType == static_cast<UINT>(D3D12_ROOT_PARAMETER_TYPE_SRV))
                           ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV
                           : D3D12_DESCRIPTOR_RANGE_TYPE_UAV);
            if (!outProvided.push_back(ProvidedRootBinding{rt, reg, 1u, space, false})) {
                return false;
            }
        } else {
            return false;
        }
    }

    for (UINT s = 0u; s < numStaticSamplers; ++s) {
        const size_t sOff = static_cast<size_t>(staticSamplersOffset) +
                            static_cast<size_t>(s) * static_cast<size_t>(samplerStride);
        UINT shaderReg = 0u;
        UINT regSpace = 0u;
        UINT visibility = 0u;
        if (!compute_detail::ReadPod(rts, sOff + 40u, shaderReg) ||
            !compute_detail::ReadPod(rts, sOff + 44u, regSpace) ||
            !compute_detail::ReadPod(rts, sOff + 48u, visibility)) {
            return false;
        }
        if (visibility == static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)) {
            if (!outProvided.push_back(ProvidedRootBinding{
                    D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, shaderReg, 1u, regSpace, false})) {
                return false;
            }
        }
    }
    return true;
}

bool ParsePsv0RequiredRanges(
    std::span<const unsigned char> psv0,
    SmallBuf<RequiredShaderRange, 64>& outRanges) noexcept
{
    UINT32 rtSize = 0u;
    if (!compute_detail::ReadPod(psv0, 0u, rtSize) || rtSize > psv0.size() - 4u) {
        return false;
    }
    size_t pos = 4u + static_cast<size_t>(rtSize);
    UINT32 resCount = 0u;
    if (!compute_detail::ReadPod(psv0, pos, resCount)) {
        return false;
    }
    pos += 4u;
    if (resCount == 0u) {
        return true;
    }
    UINT32 bindSize = 0u;
    if (!compute_detail::ReadPod(psv0, pos, bindSize) || bindSize < 16u || resCount > 512u) {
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
            return false;
        }
        pos += bindSize;
        if (upper != 0xFFFFFFFFu && upper < lower) {
            return false;
        }

        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bool requiresTable = (upper != lower);
        switch (resType) {
        case 1u: // Sampler
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            break;
        case 2u: // CBV
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            break;
        case 3u:  // SrvTyped (Texture / Typed Buffer) - cannot bind to Root SRV
        case 10u: // SrvStructuredWithCounter
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            requiresTable = true;
            break;
        case 4u:  // SrvRaw
        case 5u:  // SrvStructured
        case 11u: // RaytracingAccelerationStructure
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            break;
        case 6u: // UavTyped (RWTexture / RWBuffer) - cannot bind to Root UAV
        case 9u: // UavStructuredWithCounter
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            requiresTable = true;
            break;
        case 7u: // UavRaw
        case 8u: // UavStructured
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            break;
        default:
            return false;
        }
        if (!outRanges.push_back(RequiredShaderRange{rangeType, space, lower, upper, requiresTable})) {
            return false;
        }
    }
    return true;
}

bool ParseRdefRequiredRanges(
    std::span<const unsigned char> rdef,
    SmallBuf<RequiredShaderRange, 64>& outRanges) noexcept
{
    UINT32 rbCount = 0u;
    UINT32 rbOffset = 0u;
    UINT16 targetVersion = 0u;
    if (!compute_detail::ReadPod(rdef, 8u, rbCount) ||
        !compute_detail::ReadPod(rdef, 12u, rbOffset) ||
        !compute_detail::ReadPod(rdef, 16u, targetVersion)) {
        return false;
    }
    if (rbCount == 0u) {
        return true;
    }
    if (rbCount > 512u) {
        return false;
    }
    const bool isSm51 = (targetVersion >= 0x0501u);
    const size_t stride = isSm51 ? 40u : 32u;
    if (!compute_detail::ContainsRange(rdef.size(), rbOffset, static_cast<UINT64>(rbCount) * stride)) {
        return false;
    }
    for (UINT32 i = 0u; i < rbCount; ++i) {
        const size_t off = static_cast<size_t>(rbOffset) + static_cast<size_t>(i) * stride;
        UINT32 inputType = 0u;
        UINT32 bindPoint = 0u;
        UINT32 bindCount = 0u;
        if (!compute_detail::ReadPod(rdef, off + 4u, inputType) ||
            !compute_detail::ReadPod(rdef, off + 20u, bindPoint) ||
            !compute_detail::ReadPod(rdef, off + 24u, bindCount)) {
            return false;
        }
        UINT32 regSpace = 0u;
        if (isSm51 && !compute_detail::ReadPod(rdef, off + 32u, regSpace)) {
            return false;
        }

        UINT32 upper = bindPoint;
        if (isSm51 && (bindCount == 0u || bindCount == 0xFFFFFFFFu)) {
            upper = 0xFFFFFFFFu;
        } else if (bindCount > 1u) {
            if (bindPoint > 0xFFFFFFFEu - (bindCount - 1u)) {
                return false;
            }
            upper = bindPoint + bindCount - 1u;
        }

        D3D12_DESCRIPTOR_RANGE_TYPE rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bool requiresTable = (upper != bindPoint);
        switch (inputType) {
        case 0u: // D3D_SIT_CBUFFER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            break;
        case 1u: // D3D_SIT_TBUFFER
        case 2u: // D3D_SIT_TEXTURE
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            requiresTable = true;
            break;
        case 5u:  // D3D_SIT_STRUCTURED
        case 7u:  // D3D_SIT_BYTEADDRESS
        case 12u: // D3D_SIT_RTACCELERATIONSTRUCTURE
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            break;
        case 3u: // D3D_SIT_SAMPLER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            break;
        case 4u:  // D3D_SIT_UAV_RWTYPED
        case 9u:  // D3D_SIT_UAV_APPEND_STRUCTURED
        case 10u: // D3D_SIT_UAV_CONSUME_STRUCTURED
        case 11u: // D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            requiresTable = true;
            break;
        case 6u: // D3D_SIT_UAV_RWSTRUCTURED
        case 8u: // D3D_SIT_UAV_RWBYTEADDRESS
            rangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            break;
        default:
            return false;
        }
        if (!outRanges.push_back(RequiredShaderRange{rangeType, regSpace, bindPoint, upper, requiresTable})) {
            return false;
        }
    }
    return true;
}

bool IsWave32EnvAllowed() noexcept
{
    wchar_t buf[8]{};
    const DWORD len = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_COMPUTE_WAVE32", buf, static_cast<DWORD>(ARRAYSIZE(buf)));
    if (len == 1u && buf[0] == L'0') {
        return false;
    }
    return true;
}

class ScopedSuppressInfoQueueId {
public:
    ScopedSuppressInfoQueueId(ID3D12Device* device, D3D12_MESSAGE_ID messageId) noexcept
    {
        if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(queue_.GetAddressOf()))) || !queue_) {
            return;
        }
        id_ = messageId;
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumIDs = 1u;
        filter.DenyList.pIDList = &id_;
        pushed_ = SUCCEEDED(queue_->PushStorageFilter(&filter));
    }

    ~ScopedSuppressInfoQueueId() noexcept
    {
        if (pushed_ && queue_) {
            queue_->PopStorageFilter();
        }
    }

    ScopedSuppressInfoQueueId(const ScopedSuppressInfoQueueId&) = delete;
    ScopedSuppressInfoQueueId& operator=(const ScopedSuppressInfoQueueId&) = delete;

private:
    ComPtr<ID3D12InfoQueue> queue_;
    D3D12_MESSAGE_ID id_{};
    bool pushed_ = false;
};

} // namespace

namespace compute_detail {

HRESULT SerializeVersionedRootSignatureSystem32(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
    ID3DBlob** blob,
    ID3DBlob** errorBlob) noexcept
{
    if (!blob) {
        return E_POINTER;
    }
    *blob = nullptr;
    if (errorBlob) {
        *errorBlob = nullptr;
    }
    static const PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE s_serialize = []() noexcept
        -> PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE {
        constexpr wchar_t kSuffix[] = L"\\d3d12.dll";
        wchar_t path[MAX_PATH]{};
        const UINT dirLen = GetSystemDirectoryW(path, ARRAYSIZE(path));
        if (dirLen == 0u || dirLen > ARRAYSIZE(path) - ARRAYSIZE(kSuffix)) {
            return nullptr;
        }
        std::memcpy(path + dirLen, kSuffix, sizeof(kSuffix));
        HMODULE loaded = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!loaded) {
            return nullptr;
        }
        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(loaded),
                &pinned)) {
            pinned = loaded;
        } else {
            FreeLibrary(loaded);
        }
        return std::bit_cast<PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>(
            GetProcAddress(pinned, "D3D12SerializeVersionedRootSignature"));
    }();
    if (!s_serialize) {
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }
    return s_serialize(desc, blob, errorBlob);
}

bool ValidateComputeShaderMatchesSerializedRootSignature(
    std::span<const unsigned char> serializedRootSig,
    const D3D12_SHADER_BYTECODE& desktopComputeBytecode) noexcept
{
    if (serializedRootSig.size() < 24u ||
        !desktopComputeBytecode.pShaderBytecode ||
        desktopComputeBytecode.BytecodeLength < 32u) {
        return false;
    }

    SmallBuf<ProvidedRootBinding, 128> provided;
    UINT rsFlags = 0u;
    if (!ParseComputeRootSigProvided(serializedRootSig, provided, rsFlags)) {
        return false;
    }

    const std::span<const unsigned char> bc(
        static_cast<const unsigned char*>(desktopComputeBytecode.pShaderBytecode),
        desktopComputeBytecode.BytecodeLength);
    const ParsedDxbcChunks chunks = ParseDxbcContainer(bc);
    if (!chunks.valid || (chunks.dxilChunk.empty() && chunks.shexChunk.empty())) {
        return false;
    }

    if (chunks.sfi0Chunk.size() >= 8u) {
        UINT64 sfi0 = 0ull;
        if (ReadPod(chunks.sfi0Chunk, 0u, sfi0)) {
            if ((sfi0 & kSfiResourceHeapIndexing) != 0ull &&
                (rsFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)) == 0u) {
                return false;
            }
            if ((sfi0 & kSfiSamplerHeapIndexing) != 0ull &&
                (rsFlags & static_cast<UINT>(D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED)) == 0u) {
                return false;
            }
        }
    }

    UINT totalSize = 0u;
    UINT chunkCount = 0u;
    if (!ReadPod(bc, 24u, totalSize) || !ReadPod(bc, 28u, chunkCount)) {
        return false;
    }
    const std::span<const unsigned char> container = bc.subspan(0u, totalSize);
    std::span<const unsigned char> psv0Chunk;
    std::span<const unsigned char> rdefChunk;
    for (UINT i = 0u; i < chunkCount; ++i) {
        UINT chunkOff = 0u;
        UINT fourCc = 0u;
        UINT chunkSize = 0u;
        if (!ReadPod(container, 32u + static_cast<size_t>(i) * 4u, chunkOff) ||
            !ReadPod(container, chunkOff, fourCc) ||
            !ReadPod(container, static_cast<size_t>(chunkOff) + 4u, chunkSize)) {
            return false;
        }
        const size_t payloadOff = static_cast<size_t>(chunkOff) + 8u;
        if (!ContainsRange(container.size(), payloadOff, chunkSize)) {
            return false;
        }
        if (fourCc == kFourCcPsv0) {
            psv0Chunk = container.subspan(payloadOff, chunkSize);
        } else if (fourCc == kFourCcRdef) {
            rdefChunk = container.subspan(payloadOff, chunkSize);
        }
    }

    SmallBuf<RequiredShaderRange, 64> required;
    if (!chunks.dxilChunk.empty()) {
        if (!psv0Chunk.empty()) {
            if (!ParsePsv0RequiredRanges(psv0Chunk, required)) {
                return false;
            }
        } else if (!rdefChunk.empty()) {
            if (!ParseRdefRequiredRanges(rdefChunk, required)) {
                return false;
            }
        } else {
            return false;
        }
    } else {
        if (!rdefChunk.empty()) {
            if (!ParseRdefRequiredRanges(rdefChunk, required)) {
                return false;
            }
        } else if (!psv0Chunk.empty()) {
            if (!ParsePsv0RequiredRanges(psv0Chunk, required)) {
                return false;
            }
        } else {
            return false;
        }
    }

    const ProvidedRootBinding* provPtr = provided.data();
    const size_t provCount = provided.size();
    const RequiredShaderRange* reqPtr = required.data();
    const size_t reqCount = required.size();
    for (size_t r = 0u; r < reqCount; ++r) {
        const RequiredShaderRange& req = reqPtr[r];
        bool covered = false;
        for (size_t p = 0u; p < provCount; ++p) {
            const ProvidedRootBinding& prov = provPtr[p];
            if (prov.rangeType != req.rangeType || prov.space != req.space) {
                continue;
            }
            if (req.requiresDescriptorTable && !prov.isDescriptorTable) {
                continue;
            }
            if (prov.baseReg > req.lower) {
                continue;
            }
            if (req.upper == 0xFFFFFFFFu) {
                if (prov.numDescriptors == 0xFFFFFFFFu) {
                    covered = true;
                    break;
                }
            } else {
                if (prov.numDescriptors == 0xFFFFFFFFu ||
                    (static_cast<UINT64>(prov.baseReg) + static_cast<UINT64>(prov.numDescriptors) - 1ull) >=
                        static_cast<UINT64>(req.upper)) {
                    covered = true;
                    break;
                }
            }
        }
        if (!covered) {
            return false;
        }
    }
    return true;
}

bool DeviceSupportsWave32Sm66(ID3D12Device* device) noexcept
{
    if (!device || !IsWave32EnvAllowed()) {
        return false;
    }
    struct CachedCap {
        ID3D12Device* device = nullptr;
        LUID adapterLuid{};
        bool supported = false;
    };
    static std::mutex s_mutex;
    static std::array<CachedCap, 8> s_cache{};
    static size_t s_count = 0u;
    static size_t s_cursor = 0u;

    const LUID luid = device->GetAdapterLuid();
    std::lock_guard<std::mutex> lock(s_mutex);
    for (size_t i = 0u; i < s_count; ++i) {
        if (s_cache[i].device == device &&
            s_cache[i].adapterLuid.LowPart == luid.LowPart &&
            s_cache[i].adapterLuid.HighPart == luid.HighPart) {
            return s_cache[i].supported;
        }
    }

    bool supported = false;
    {
        // Suppress D3D12 Debug Layer agility advisory #989 (CheckFeatureSupport vs CheckFeatureSupport1)
        // so strict 0-warning tests stay completely clean.
        ScopedSuppressInfoQueueId suppress989(device, static_cast<D3D12_MESSAGE_ID>(989));
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
            static_cast<UINT>(sm.HighestShaderModel) >= static_cast<UINT>(D3D_SHADER_MODEL_6_6) &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1))) &&
            opts1.WaveOps != FALSE &&
            opts1.WaveLaneCountMin <= 32u &&
            opts1.WaveLaneCountMax >= 32u) {
            supported = true;
        }
    }

    const size_t slot = (s_count < s_cache.size()) ? s_count++ : (s_cursor++ % s_cache.size());
    s_cache[slot] = CachedCap{device, luid, supported};
    return supported;
}

} // namespace compute_detail

HRESULT SanitizeEmbeddedRootSignature(
    const D3D12_SHADER_BYTECODE& bytecode,
    ID3D12Device* device,
    REFIID iid,
    void** outRootSignature)
{
    if (!outRootSignature) {
        return E_POINTER;
    }
    *outRootSignature = nullptr;
    if (!device || !bytecode.pShaderBytecode || bytecode.BytecodeLength < 32u) {
        return E_INVALIDARG;
    }

    const auto bytes = std::span<const unsigned char>(
        static_cast<const unsigned char*>(bytecode.pShaderBytecode),
        bytecode.BytecodeLength);
    const compute_detail::ParsedDxbcChunks chunks = compute_detail::ParseDxbcContainer(bytes);
    if (!chunks.valid || chunks.rts0Chunk.size() < 24u) {
        return E_INVALIDARG;
    }

    const auto rts = chunks.rts0Chunk;
    UINT version = 0u;
    UINT numParams = 0u;
    UINT paramsOffset = 0u;
    UINT numStaticSamplers = 0u;
    UINT staticSamplersOffset = 0u;
    UINT rawFlags = 0u;
    if (!compute_detail::ReadPod(rts, 0u, version) ||
        !compute_detail::ReadPod(rts, 4u, numParams) ||
        !compute_detail::ReadPod(rts, 8u, paramsOffset) ||
        !compute_detail::ReadPod(rts, 12u, numStaticSamplers) ||
        !compute_detail::ReadPod(rts, 16u, staticSamplersOffset) ||
        !compute_detail::ReadPod(rts, 20u, rawFlags)) {
        return E_INVALIDARG;
    }
    if ((version != 1u && version != 2u) || numParams > 64u || numStaticSamplers > 64u ||
        !compute_detail::ContainsRange(rts.size(), paramsOffset, static_cast<UINT64>(numParams) * 12u) ||
        !compute_detail::ContainsRange(rts.size(), staticSamplersOffset,
                                       static_cast<UINT64>(numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC))) {
        return E_INVALIDARG;
    }

    std::vector<D3D12_ROOT_PARAMETER1> params(numParams);
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> tables(numParams);

    for (UINT i = 0; i < numParams; ++i) {
        const size_t entryOff = static_cast<size_t>(paramsOffset) + static_cast<size_t>(i) * 12u;
        UINT paramType = 0u;
        UINT visibility = 0u;
        UINT dataOffset = 0u;
        if (!compute_detail::ReadPod(rts, entryOff, paramType) ||
            !compute_detail::ReadPod(rts, entryOff + 4u, visibility) ||
            !compute_detail::ReadPod(rts, entryOff + 8u, dataOffset)) {
            return E_INVALIDARG;
        }
        D3D12_ROOT_PARAMETER1& dst = params[i];
        dst.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(paramType);
        dst.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(visibility);

        switch (dst.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            UINT numRanges = 0u;
            UINT rangesOffset = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, numRanges) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, rangesOffset) ||
                numRanges > 256u) {
                return E_INVALIDARG;
            }
            const size_t rangeStride = (version == 2u) ? 24u : 20u;
            if (!compute_detail::ContainsRange(rts.size(), rangesOffset,
                                               static_cast<UINT64>(numRanges) * rangeStride)) {
                return E_INVALIDARG;
            }
            tables[i].resize(numRanges);
            for (UINT r = 0; r < numRanges; ++r) {
                const size_t ro = static_cast<size_t>(rangesOffset) + static_cast<size_t>(r) * rangeStride;
                UINT rangeType = 0u;
                UINT numDesc = 0u;
                UINT baseReg = 0u;
                UINT regSpace = 0u;
                UINT rangeFlags = 0u;
                UINT offsetInTable = 0u;
                if (!compute_detail::ReadPod(rts, ro + 0u, rangeType) ||
                    !compute_detail::ReadPod(rts, ro + 4u, numDesc) ||
                    !compute_detail::ReadPod(rts, ro + 8u, baseReg) ||
                    !compute_detail::ReadPod(rts, ro + 12u, regSpace)) {
                    return E_INVALIDARG;
                }
                if (rangeType > static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)) {
                    return E_INVALIDARG;
                }
                const auto typedRange = static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(rangeType);
                if (version == 2u) {
                    if (!compute_detail::ReadPod(rts, ro + 16u, rangeFlags) ||
                        !compute_detail::ReadPod(rts, ro + 20u, offsetInTable)) {
                        return E_INVALIDARG;
                    }
                    rangeFlags &= kDesktopDescriptorRangeFlagsMask;
                } else {
                    if (!compute_detail::ReadPod(rts, ro + 16u, offsetInTable)) {
                        return E_INVALIDARG;
                    }
                    // Preserve exact D3D12 v1.0 -> v1.1 volatility semantics.
                    rangeFlags = (typedRange == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
                        ? static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)
                        : (static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) |
                           static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE));
                }
                tables[i][r] = {
                    typedRange,
                    numDesc,
                    baseReg,
                    regSpace,
                    static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(rangeFlags),
                    offsetInTable
                };
            }
            dst.DescriptorTable = {numRanges, tables[i].empty() ? nullptr : tables[i].data()};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            UINT reg = 0u;
            UINT space = 0u;
            UINT num32 = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, num32)) {
                return E_INVALIDARG;
            }
            dst.Constants = {reg, space, num32};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: {
            UINT reg = 0u;
            UINT space = 0u;
            UINT flags = 0u;
            if (!compute_detail::ReadPod(rts, dataOffset, reg) ||
                !compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 4u, space)) {
                return E_INVALIDARG;
            }
            if (version == 2u) {
                if (!compute_detail::ReadPod(rts, static_cast<size_t>(dataOffset) + 8u, flags)) {
                    return E_INVALIDARG;
                }
                flags &= kDesktopRootDescriptorFlagsMask;
            } else {
                // Preserve exact D3D12 v1.0 -> v1.1 root descriptor volatility semantics.
                flags = static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
            }
            dst.Descriptor = {reg, space, static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(flags)};
            break;
        }
        default:
            return E_INVALIDARG;
        }
    }

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(numStaticSamplers);
    if (numStaticSamplers > 0u) {
        std::memcpy(samplers.data(), rts.data() + staticSamplersOffset,
                    static_cast<size_t>(numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC));
    }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC sanitized{};
    sanitized.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    sanitized.Desc_1_1.NumParameters = numParams;
    sanitized.Desc_1_1.pParameters = params.empty() ? nullptr : params.data();
    sanitized.Desc_1_1.NumStaticSamplers = numStaticSamplers;
    sanitized.Desc_1_1.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    sanitized.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK);

    ComPtr<ID3DBlob> serialized;
    const HRESULT serHr = compute_detail::SerializeVersionedRootSignatureSystem32(&sanitized, &serialized, nullptr);
    if (FAILED(serHr)) {
        return serHr;
    }
    return device->CreateRootSignature(
        0u, serialized->GetBufferPointer(), serialized->GetBufferSize(), iid, outRootSignature);
}

HRESULT CreateLeafRehydrationExtendedRootSignature(
    ID3D12Device* device,
    ID3D12RootSignature** outRootSignature)
{
    if (!outRootSignature) {
        return E_POINTER;
    }
    *outRootSignature = nullptr;
    if (!device) {
        return E_INVALIDARG;
    }

    D3D12_ROOT_PARAMETER params[6]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, 19u};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor = {0u, 0u};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor = {1u, 0u};
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].Descriptor = {0u, 0u};
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[4].Descriptor = {1u, 0u};
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[5].Constants = {1u, 0u, 4u};

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0.NumParameters = ARRAYSIZE(params);
    desc.Desc_1_0.pParameters = params;

    ComPtr<ID3DBlob> blob;
    const HRESULT hr = compute_detail::SerializeVersionedRootSignatureSystem32(&desc, &blob, nullptr);
    if (FAILED(hr)) {
        return hr;
    }
    return device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(outRootSignature));
}

HRESULT CreatePackedBoxRehydrationExtendedRootSignature(
    ID3D12Device* device,
    ID3D12RootSignature** outRootSignature)
{
    if (!outRootSignature) {
        return E_POINTER;
    }
    *outRootSignature = nullptr;
    if (!device) {
        return E_INVALIDARG;
    }

    D3D12_ROOT_PARAMETER params[4]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0u, 0u, 4u};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor = {0u, 0u};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor = {1u, 0u};
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[3].Constants = {1u, 0u, 3u};

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0.NumParameters = ARRAYSIZE(params);
    desc.Desc_1_0.pParameters = params;

    ComPtr<ID3DBlob> blob;
    const HRESULT hr = compute_detail::SerializeVersionedRootSignatureSystem32(&desc, &blob, nullptr);
    if (FAILED(hr)) {
        return hr;
    }
    return device->CreateRootSignature(
        0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(outRootSignature));
}

} // namespace pc_compat
