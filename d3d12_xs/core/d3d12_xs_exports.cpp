#include "d3d12_xs_internal.h"
#include "cmdlist_telemetry.h"
#include "device/device_internal.h"
#include "../../common/runtime_context.h"
#include "translated_gfx/translated_gfx_internal.h"
#include "uma/uma_buffer_refresh.h"
#include "../translated/menu_pso_prewarm.h"
#include "../translated/graphics_warm_record.h"
#include "../translated/translated_pipeline_library.h"
#include "../translated/translated_graphics_bridge.h"
#include "../translated/translated_root_signature_cache.h"

#include <climits>
#include <fstream>
#include <string_view>


namespace pc_compat::d3d12_internal {
namespace {

void CALLBACK ReportD3D12MessageOrigin(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity,
                                        D3D12_MESSAGE_ID id, LPCSTR description, void*) noexcept
{
    const bool renderArea = id == D3D12_MESSAGE_ID_DRAW_POTENTIALLY_OUTSIDE_OF_VALID_RENDER_AREA;
    const bool barrierMismatch = id == D3D12_MESSAGE_ID_RESOURCE_BARRIER_BEFORE_AFTER_MISMATCH;
    if (!renderArea && !barrierMismatch && severity > D3D12_MESSAGE_SEVERITY_ERROR) {
        return;
    }
    static std::atomic<UINT> renderAreaCount{};
    static std::atomic<UINT> barrierCount{};
    static std::atomic<UINT> errorCount{};
    auto& count = renderArea ? renderAreaCount : (barrierMismatch ? barrierCount : errorCount);
    const UINT sample = count.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (sample > 32u && (sample & (sample - 1u)) != 0u) {
        return;
    }
    wchar_t path[1024]{};
    const DWORD len = GetEnvironmentVariableW(L"PC_COMPAT_TELEMETRY_FILE", path, 992u);
    if (len == 0u || len >= 992u) {
        return;
    }
    static constexpr wchar_t suffix[] = L".barriers.txt";
    std::memcpy(path + len, suffix, sizeof(suffix));
    void* stack[28]{};
    const USHORT depth = CaptureStackBackTrace(1u, static_cast<DWORD>(std::size(stack)), stack, nullptr);
    const auto module = GetModuleHandleW(L"d3d12_xs.dll");
    char line[640]{};
    int used = std::snprintf(line, sizeof(line), "#%u sample=%u d3d12_xs RVAs:",
                             static_cast<UINT>(id), sample);
    for (USHORT i = 0u; i < depth && used > 0 && used < 600; ++i) {
        MEMORY_BASIC_INFORMATION info{};
        if (module && VirtualQuery(stack[i], &info, sizeof(info)) && info.AllocationBase == module) {
            used += std::snprintf(line + used, sizeof(line) - static_cast<size_t>(used), " %llX",
                                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(stack[i]) -
                                                                 reinterpret_cast<uintptr_t>(module)));
        }
    }
    if (used > 0 && used < static_cast<int>(sizeof(line) - 1u)) {
        line[used++] = '\n';
        const HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0u;
            WriteFile(file, line, static_cast<DWORD>(used), &written, nullptr);
            if (description) {
                const size_t length = (std::min)(std::strlen(description), size_t{2048u});
                WriteFile(file, description, static_cast<DWORD>(length), &written, nullptr);
                WriteFile(file, "\n", 1u, &written, nullptr);
            }
            CloseHandle(file);
        }
    }
}

void EnsureBarrierOriginCallback(ID3D12Device& device, ID3D12InfoQueue& infoQueue) noexcept
{
    static constexpr GUID kRegistration =
        {0xea3bfe77, 0xe82b, 0x49d1, {0xb5, 0x28, 0x02, 0x9d, 0x9b, 0x68, 0x05, 0xb5}};
    static std::mutex registrationMutex;
    const std::lock_guard lock(registrationMutex);
    DWORD cookie = 0u;
    UINT bytes = sizeof(cookie);
    // The native device owns both this marker and the InfoQueue registrations.
    // A native interface can outlive all Scarlett wrappers, so wrapper counts
    // and recycled COM addresses cannot determine when to register again.
    if (device.GetPrivateData(kRegistration, &bytes, &cookie) != DXGI_ERROR_NOT_FOUND) {
        return;
    }
    ComPtr<ID3D12InfoQueue1> queue;
    if (FAILED(infoQueue.QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) || !queue) {
        return;
    }
    // Raw devices may outlive the caller's d3d12_xs.dll handle. Keep the
    // opt-in callback code loaded without retaining any device reference.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&ReportD3D12MessageOrigin), &pinned)) {
        return;
    }
    if (SUCCEEDED(queue->RegisterMessageCallback(
            &ReportD3D12MessageOrigin, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie)) &&
        FAILED(device.SetPrivateData(kRegistration, sizeof(cookie), &cookie))) {
        // The marker was not published. Roll back only the cookie we own.
        (void)queue->UnregisterMessageCallback(cookie);
    }
}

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

constexpr UINT kMaxSanitizableRootParameters = 256u;
constexpr UINT kMaxSanitizableDescriptorRanges = 1024u;

constexpr UINT kKnownVirtualMemoryFlagsMask =
    static_cast<UINT>(D3D12XBOX_VIRTUAL_MEMORY_FLAG_USE_LARGE_PAGES) |
    static_cast<UINT>(D3D12XBOX_VIRTUAL_MEMORY_FLAG_ALLOW_OVERCOMMIT);

// ---------------------------------------------------------------------------
// Virtual Memory Configuration State (D3D12ConfigureVirtualMemoryX)
// ---------------------------------------------------------------------------

D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS DefaultVirtualMemoryParameters() noexcept
{
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS defaults{};
    defaults.Version = D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION;
    defaults.Flags = D3D12XBOX_VIRTUAL_MEMORY_FLAG_NONE;
    defaults.PageSizeBytes = D3D12XBOX_PAGE_SIZE_64KB;
    defaults.GraphicsVaPoolSizeBytes = D3D12XBOX_DEFAULT_GRAPHICS_VA_POOL_BYTES;
    defaults.ComputeVaPoolSizeBytes = D3D12XBOX_DEFAULT_COMPUTE_VA_POOL_BYTES;
    defaults.SharedVaPoolSizeBytes = D3D12XBOX_DEFAULT_SHARED_VA_POOL_BYTES;
    return defaults;
}

bool IsValidPageSize(UINT64 pageSize) noexcept
{
    return pageSize == D3D12XBOX_PAGE_SIZE_4KB ||
           pageSize == D3D12XBOX_PAGE_SIZE_64KB ||
           pageSize == D3D12XBOX_PAGE_SIZE_2MB ||
           pageSize == D3D12XBOX_PAGE_SIZE_4MB;
}

bool ValidateAndNormalizeVaPool(
    UINT64 requestedBytes,
    UINT64 defaultBytes,
    UINT64 pageSizeBytes,
    UINT64& outBytes) noexcept
{
    if (requestedBytes == 0ULL) {
        outBytes = defaultBytes;
        return true;
    }
    if (requestedBytes < pageSizeBytes ||
        requestedBytes > D3D12XBOX_MAX_SINGLE_VA_POOL_BYTES ||
        (requestedBytes % pageSizeBytes) != 0ULL) {
        return false;
    }
    outBytes = requestedBytes;
    return true;
}

struct VirtualMemoryConfigStore {
    std::mutex mutex;
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS current = DefaultVirtualMemoryParameters();
};

VirtualMemoryConfigStore& VmStore()
{
    static VirtualMemoryConfigStore store;
    return store;
}

D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS SnapshotVirtualMemoryConfig()
{
    auto& store = VmStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    return store.current;
}

// ---------------------------------------------------------------------------
// Root Signature Sanitization Helper
// ---------------------------------------------------------------------------

struct SanitizedRootSignatureStorage {
    static constexpr UINT kInlineParamCapacity = 16u;
    static constexpr UINT kInlineRangeCapacity = 64u;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    std::array<D3D12_ROOT_PARAMETER1, kInlineParamCapacity> inlineParams1{};
    std::array<D3D12_DESCRIPTOR_RANGE1, kInlineRangeCapacity> inlineRanges1{};
    std::vector<D3D12_ROOT_PARAMETER1> heapParams1;
    std::vector<D3D12_DESCRIPTOR_RANGE1> heapRanges1;
};

bool SanitizeParameters1(
    UINT numParams,
    const D3D12_ROOT_PARAMETER1* srcParams,
    SanitizedRootSignatureStorage& storage,
    const D3D12_ROOT_PARAMETER1*& outParams)
{
    outParams = srcParams;
    if (numParams == 0u || !srcParams || numParams > kMaxSanitizableRootParameters) {
        return false;
    }

    bool changed = false;
    size_t totalCopiedRanges = 0u;
    for (UINT i = 0; i < numParams; ++i) {
        const auto& p = srcParams[i];
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const UINT raw = static_cast<UINT>(p.Descriptor.Flags);
            if ((raw & ~kDesktopRootDescriptorFlagsMask) != 0u) {
                changed = true;
            }
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                   p.DescriptorTable.pDescriptorRanges != nullptr &&
                   p.DescriptorTable.NumDescriptorRanges <= kMaxSanitizableDescriptorRanges) {
            totalCopiedRanges += p.DescriptorTable.NumDescriptorRanges;
            for (UINT r = 0; r < p.DescriptorTable.NumDescriptorRanges; ++r) {
                const UINT raw = static_cast<UINT>(p.DescriptorTable.pDescriptorRanges[r].Flags);
                if ((raw & ~kDesktopDescriptorRangeFlagsMask) != 0u) {
                    changed = true;
                    break;
                }
            }
        }
    }

    if (!changed) {
        return false;
    }

    D3D12_ROOT_PARAMETER1* dstParams = nullptr;
    if (numParams <= SanitizedRootSignatureStorage::kInlineParamCapacity) {
        dstParams = storage.inlineParams1.data();
    } else {
        storage.heapParams1.resize(numParams);
        dstParams = storage.heapParams1.data();
    }
    std::memcpy(dstParams, srcParams, static_cast<size_t>(numParams) * sizeof(D3D12_ROOT_PARAMETER1));

    D3D12_DESCRIPTOR_RANGE1* dstRanges = nullptr;
    if (totalCopiedRanges > 0u) {
        if (totalCopiedRanges <= SanitizedRootSignatureStorage::kInlineRangeCapacity) {
            dstRanges = storage.inlineRanges1.data();
        } else {
            storage.heapRanges1.resize(totalCopiedRanges);
            dstRanges = storage.heapRanges1.data();
        }
    }

    size_t rangeCursor = 0u;
    for (UINT i = 0; i < numParams; ++i) {
        auto& p = dstParams[i];
        if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_SRV ||
            p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            const UINT raw = static_cast<UINT>(p.Descriptor.Flags);
            p.Descriptor.Flags = static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(
                raw & kDesktopRootDescriptorFlagsMask);
        } else if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                   p.DescriptorTable.pDescriptorRanges != nullptr &&
                   p.DescriptorTable.NumDescriptorRanges > 0u &&
                   p.DescriptorTable.NumDescriptorRanges <= kMaxSanitizableDescriptorRanges) {
            const UINT count = p.DescriptorTable.NumDescriptorRanges;
            D3D12_DESCRIPTOR_RANGE1* slice = dstRanges + rangeCursor;
            std::memcpy(slice, p.DescriptorTable.pDescriptorRanges,
                        static_cast<size_t>(count) * sizeof(D3D12_DESCRIPTOR_RANGE1));
            for (UINT r = 0u; r < count; ++r) {
                const UINT raw = static_cast<UINT>(slice[r].Flags);
                slice[r].Flags = static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(
                    raw & kDesktopDescriptorRangeFlagsMask);
            }
            p.DescriptorTable.pDescriptorRanges = slice;
            rangeCursor += count;
        }
    }
    outParams = dstParams;
    return true;
}

bool BuildSanitizedRootSignatureCopy(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& src,
    SanitizedRootSignatureStorage& outStorage)
{
    outStorage.desc = src;
    bool modified = false;

    switch (src.Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0: {
        const UINT rawFlags = static_cast<UINT>(src.Desc_1_0.Flags);
        const UINT cleanFlags = rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK;
        if (cleanFlags != rawFlags) {
            outStorage.desc.Desc_1_0.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cleanFlags);
            modified = true;
        }
        break;
    }
    case D3D_ROOT_SIGNATURE_VERSION_1_1: {
        const UINT rawFlags = static_cast<UINT>(src.Desc_1_1.Flags);
        const UINT cleanFlags = rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK;
        if (cleanFlags != rawFlags) {
            outStorage.desc.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cleanFlags);
            modified = true;
        }
        const D3D12_ROOT_PARAMETER1* cleanParams = src.Desc_1_1.pParameters;
        if (SanitizeParameters1(src.Desc_1_1.NumParameters, src.Desc_1_1.pParameters,
                                outStorage, cleanParams)) {
            outStorage.desc.Desc_1_1.pParameters = cleanParams;
            modified = true;
        }
        break;
    }
    case D3D_ROOT_SIGNATURE_VERSION_1_2: {
        const UINT rawFlags = static_cast<UINT>(src.Desc_1_2.Flags);
        const UINT cleanFlags = rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK;
        if (cleanFlags != rawFlags) {
            outStorage.desc.Desc_1_2.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cleanFlags);
            modified = true;
        }
        const D3D12_ROOT_PARAMETER1* cleanParams = src.Desc_1_2.pParameters;
        if (SanitizeParameters1(src.Desc_1_2.NumParameters, src.Desc_1_2.pParameters,
                                outStorage, cleanParams)) {
            outStorage.desc.Desc_1_2.pParameters = cleanParams;
            modified = true;
        }
        break;
    }
    default:
        return false;
    }

    return modified;
}

bool ReadPodU32(const unsigned char* base, size_t size, size_t offset, UINT& outVal) noexcept
{
    if (!base || offset > size || (size - offset) < sizeof(UINT)) {
        return false;
    }
    std::memcpy(&outVal, base + offset, sizeof(UINT));
    return true;
}

bool WritePodU32(unsigned char* base, size_t size, size_t offset, UINT val) noexcept
{
    if (!base || offset > size || (size - offset) < sizeof(UINT)) {
        return false;
    }
    std::memcpy(base + offset, &val, sizeof(UINT));
    return true;
}

bool ContainsByteRange(size_t totalSize, size_t offset, UINT64 length) noexcept
{
    return offset <= totalSize && length <= static_cast<UINT64>(totalSize - offset);
}

bool LocateRts0Payload(const unsigned char* data, size_t size, size_t& outOffset, size_t& outSize) noexcept
{
    outOffset = 0u;
    outSize = 0u;
    if (!data || size < 24u) {
        return false;
    }
    if (size >= 32u && std::memcmp(data, "DXBC", 4u) == 0) {
        UINT chunkCount = 0u;
        if (!ReadPodU32(data, size, 28u, chunkCount) || chunkCount == 0u || chunkCount > 64u) {
            return false;
        }
        if (!ContainsByteRange(size, 32u, static_cast<UINT64>(chunkCount) * 4u)) {
            return false;
        }
        for (UINT i = 0u; i < chunkCount; ++i) {
            UINT chunkOff = 0u;
            if (!ReadPodU32(data, size, 32u + static_cast<size_t>(i) * 4u, chunkOff)) {
                return false;
            }
            if (chunkOff < 32u || !ContainsByteRange(size, chunkOff, 8u)) {
                continue;
            }
            if (std::memcmp(data + chunkOff, "RTS0", 4u) != 0) {
                continue;
            }
            UINT chunkSize = 0u;
            if (!ReadPodU32(data, size, static_cast<size_t>(chunkOff) + 4u, chunkSize) ||
                chunkSize < 24u ||
                !ContainsByteRange(size, static_cast<size_t>(chunkOff) + 8u, chunkSize)) {
                return false;
            }
            outOffset = static_cast<size_t>(chunkOff) + 8u;
            outSize = chunkSize;
            return true;
        }
        return false;
    }
    UINT version = 0u;
    if (ReadPodU32(data, size, 0u, version) && (version == 1u || version == 2u || version == 3u)) {
        outOffset = 0u;
        outSize = size;
        return true;
    }
    return false;
}

HRESULT TryCreateSanitizedRootSignatureDeserializer(
    const DesktopRuntime& rt,
    LPCVOID pSrcData,
    SIZE_T SrcDataSizeInBytes,
    REFIID pRootSignatureDeserializerInterface,
    void** ppRootSignatureDeserializer) noexcept
try
{
    constexpr SIZE_T kMaxSanitizedBlobBytes = 4u * 1024u * 1024u;
    if (!rt.createRootSignatureDeserializer || !pSrcData ||
        SrcDataSizeInBytes < 24u || SrcDataSizeInBytes > kMaxSanitizedBlobBytes) {
        return E_INVALIDARG;
    }
    std::vector<unsigned char> copy(SrcDataSizeInBytes);
    std::memcpy(copy.data(), pSrcData, SrcDataSizeInBytes);

    size_t rtsOff = 0u;
    size_t rtsSize = 0u;
    if (!LocateRts0Payload(copy.data(), copy.size(), rtsOff, rtsSize)) {
        return E_INVALIDARG;
    }
    unsigned char* rts = copy.data() + rtsOff;
    UINT version = 0u;
    UINT numParams = 0u;
    UINT paramsOff = 0u;
    UINT numStaticSamplers = 0u;
    UINT staticSamplersOff = 0u;
    UINT rawFlags = 0u;
    if (!ReadPodU32(rts, rtsSize, 0u, version) ||
        !ReadPodU32(rts, rtsSize, 4u, numParams) ||
        !ReadPodU32(rts, rtsSize, 8u, paramsOff) ||
        !ReadPodU32(rts, rtsSize, 12u, numStaticSamplers) ||
        !ReadPodU32(rts, rtsSize, 16u, staticSamplersOff) ||
        !ReadPodU32(rts, rtsSize, 20u, rawFlags)) {
        return E_INVALIDARG;
    }
    if ((version != 1u && version != 2u && version != 3u) ||
        numParams > kMaxSanitizableRootParameters || numStaticSamplers > 256u) {
        return E_INVALIDARG;
    }
    const size_t samplerStride = (version == 3u)
        ? sizeof(D3D12_STATIC_SAMPLER_DESC1)
        : sizeof(D3D12_STATIC_SAMPLER_DESC);
    if (!ContainsByteRange(rtsSize, paramsOff, static_cast<UINT64>(numParams) * 12u) ||
        !ContainsByteRange(rtsSize, staticSamplersOff, static_cast<UINT64>(numStaticSamplers) * samplerStride)) {
        return E_INVALIDARG;
    }

    bool modified = false;
    const UINT cleanRootFlags = rawFlags & D3D12XBOX_DESKTOP_ROOT_SIGNATURE_FLAGS_MASK;
    if (cleanRootFlags != rawFlags) {
        WritePodU32(rts, rtsSize, 20u, cleanRootFlags);
        modified = true;
    }

    std::vector<D3D12_ROOT_PARAMETER1> params1(numParams);
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> tables1(numParams);
    bool parsedForReserialize = true;

    for (UINT i = 0u; i < numParams; ++i) {
        const size_t entryOff = static_cast<size_t>(paramsOff) + static_cast<size_t>(i) * 12u;
        UINT paramType = 0u;
        UINT visibility = 0u;
        UINT dataOff = 0u;
        if (!ReadPodU32(rts, rtsSize, entryOff, paramType) ||
            !ReadPodU32(rts, rtsSize, entryOff + 4u, visibility) ||
            !ReadPodU32(rts, rtsSize, entryOff + 8u, dataOff)) {
            return E_INVALIDARG;
        }
        D3D12_ROOT_PARAMETER1& dst = params1[i];
        dst.ParameterType = static_cast<D3D12_ROOT_PARAMETER_TYPE>(paramType);
        dst.ShaderVisibility = static_cast<D3D12_SHADER_VISIBILITY>(visibility);
        switch (dst.ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            UINT numRanges = 0u;
            UINT rangesOff = 0u;
            if (!ReadPodU32(rts, rtsSize, dataOff, numRanges) ||
                !ReadPodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 4u, rangesOff) ||
                numRanges > kMaxSanitizableDescriptorRanges) {
                return E_INVALIDARG;
            }
            const size_t rangeStride = (version >= 2u) ? 24u : 20u;
            if (!ContainsByteRange(rtsSize, rangesOff, static_cast<UINT64>(numRanges) * rangeStride)) {
                return E_INVALIDARG;
            }
            tables1[i].resize(numRanges);
            for (UINT r = 0u; r < numRanges; ++r) {
                const size_t ro = static_cast<size_t>(rangesOff) + static_cast<size_t>(r) * rangeStride;
                UINT rangeType = 0u, numDesc = 0u, baseReg = 0u, regSpace = 0u, rFlags = 0u, offInTable = 0u;
                if (!ReadPodU32(rts, rtsSize, ro + 0u, rangeType) ||
                    !ReadPodU32(rts, rtsSize, ro + 4u, numDesc) ||
                    !ReadPodU32(rts, rtsSize, ro + 8u, baseReg) ||
                    !ReadPodU32(rts, rtsSize, ro + 12u, regSpace)) {
                    return E_INVALIDARG;
                }
                if (version >= 2u) {
                    if (!ReadPodU32(rts, rtsSize, ro + 16u, rFlags) ||
                        !ReadPodU32(rts, rtsSize, ro + 20u, offInTable)) {
                        return E_INVALIDARG;
                    }
                    const UINT cleanRFlags = rFlags & kDesktopDescriptorRangeFlagsMask;
                    if (cleanRFlags != rFlags) {
                        WritePodU32(rts, rtsSize, ro + 16u, cleanRFlags);
                        rFlags = cleanRFlags;
                        modified = true;
                    }
                } else {
                    if (!ReadPodU32(rts, rtsSize, ro + 16u, offInTable)) {
                        return E_INVALIDARG;
                    }
                    rFlags = (rangeType == static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER))
                        ? static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)
                        : (static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) |
                           static_cast<UINT>(D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE));
                }
                tables1[i][r] = {
                    static_cast<D3D12_DESCRIPTOR_RANGE_TYPE>(rangeType),
                    numDesc, baseReg, regSpace,
                    static_cast<D3D12_DESCRIPTOR_RANGE_FLAGS>(rFlags),
                    offInTable
                };
            }
            dst.DescriptorTable = {numRanges, tables1[i].empty() ? nullptr : tables1[i].data()};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: {
            UINT reg = 0u, space = 0u, num32 = 0u;
            if (!ReadPodU32(rts, rtsSize, dataOff, reg) ||
                !ReadPodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 4u, space) ||
                !ReadPodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 8u, num32)) {
                return E_INVALIDARG;
            }
            dst.Constants = {reg, space, num32};
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_CBV:
        case D3D12_ROOT_PARAMETER_TYPE_SRV:
        case D3D12_ROOT_PARAMETER_TYPE_UAV: {
            UINT reg = 0u, space = 0u, dFlags = 0u;
            if (!ReadPodU32(rts, rtsSize, dataOff, reg) ||
                !ReadPodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 4u, space)) {
                return E_INVALIDARG;
            }
            if (version >= 2u) {
                if (!ReadPodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 8u, dFlags)) {
                    return E_INVALIDARG;
                }
                const UINT cleanDFlags = dFlags & kDesktopRootDescriptorFlagsMask;
                if (cleanDFlags != dFlags) {
                    WritePodU32(rts, rtsSize, static_cast<size_t>(dataOff) + 8u, cleanDFlags);
                    dFlags = cleanDFlags;
                    modified = true;
                }
            } else {
                dFlags = static_cast<UINT>(D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
            }
            dst.Descriptor = {reg, space, static_cast<D3D12_ROOT_DESCRIPTOR_FLAGS>(dFlags)};
            break;
        }
        default:
            parsedForReserialize = false;
            break;
        }
    }

    if (!modified) {
        return E_FAIL;
    }

    // Prefer re-serializing via System32 so the DXBC container checksum is valid.
    if (parsedForReserialize && rt.serializeRootSignature) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC verDesc{};
        std::vector<D3D12_STATIC_SAMPLER_DESC> samplers1;
        std::vector<D3D12_STATIC_SAMPLER_DESC1> samplers2;
        if (version == 3u) {
            samplers2.resize(numStaticSamplers);
            if (numStaticSamplers > 0u) {
                std::memcpy(samplers2.data(), rts + staticSamplersOff,
                            static_cast<size_t>(numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC1));
            }
            verDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
            verDesc.Desc_1_2.NumParameters = numParams;
            verDesc.Desc_1_2.pParameters = params1.empty() ? nullptr : params1.data();
            verDesc.Desc_1_2.NumStaticSamplers = numStaticSamplers;
            verDesc.Desc_1_2.pStaticSamplers = samplers2.empty() ? nullptr : samplers2.data();
            verDesc.Desc_1_2.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cleanRootFlags);
        } else {
            samplers1.resize(numStaticSamplers);
            if (numStaticSamplers > 0u) {
                std::memcpy(samplers1.data(), rts + staticSamplersOff,
                            static_cast<size_t>(numStaticSamplers) * sizeof(D3D12_STATIC_SAMPLER_DESC));
            }
            verDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            verDesc.Desc_1_1.NumParameters = numParams;
            verDesc.Desc_1_1.pParameters = params1.empty() ? nullptr : params1.data();
            verDesc.Desc_1_1.NumStaticSamplers = numStaticSamplers;
            verDesc.Desc_1_1.pStaticSamplers = samplers1.empty() ? nullptr : samplers1.data();
            verDesc.Desc_1_1.Flags = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(cleanRootFlags);
        }
        Microsoft::WRL::ComPtr<ID3DBlob> reSerialized;
        if (SUCCEEDED(rt.serializeRootSignature(&verDesc, reSerialized.GetAddressOf(), nullptr)) &&
            reSerialized && reSerialized->GetBufferPointer() && reSerialized->GetBufferSize() > 0u) {
            const HRESULT retryHr = rt.createRootSignatureDeserializer(
                reSerialized->GetBufferPointer(),
                reSerialized->GetBufferSize(),
                pRootSignatureDeserializerInterface,
                ppRootSignatureDeserializer);
            if (SUCCEEDED(retryHr)) {
                return retryHr;
            }
        }
    }

    return rt.createRootSignatureDeserializer(
        copy.data(),
        copy.size(),
        pRootSignatureDeserializerInterface,
        ppRootSignatureDeserializer);
}
catch (...) {
    return E_OUTOFMEMORY;
}

bool HasValidRootSignaturePointers(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& desc) noexcept
{
    switch (desc.Version) {
    case D3D_ROOT_SIGNATURE_VERSION_1_0:
        if ((desc.Desc_1_0.NumParameters > 0u && !desc.Desc_1_0.pParameters) ||
            (desc.Desc_1_0.NumStaticSamplers > 0u && !desc.Desc_1_0.pStaticSamplers)) {
            return false;
        }
        if (desc.Desc_1_0.NumParameters <= kMaxSanitizableRootParameters) {
            for (UINT i = 0; i < desc.Desc_1_0.NumParameters; ++i) {
                const auto& p = desc.Desc_1_0.pParameters[i];
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    p.DescriptorTable.NumDescriptorRanges > 0u &&
                    !p.DescriptorTable.pDescriptorRanges) {
                    return false;
                }
            }
        }
        return true;
    case D3D_ROOT_SIGNATURE_VERSION_1_1:
        if ((desc.Desc_1_1.NumParameters > 0u && !desc.Desc_1_1.pParameters) ||
            (desc.Desc_1_1.NumStaticSamplers > 0u && !desc.Desc_1_1.pStaticSamplers)) {
            return false;
        }
        if (desc.Desc_1_1.NumParameters <= kMaxSanitizableRootParameters) {
            for (UINT i = 0; i < desc.Desc_1_1.NumParameters; ++i) {
                const auto& p = desc.Desc_1_1.pParameters[i];
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    p.DescriptorTable.NumDescriptorRanges > 0u &&
                    !p.DescriptorTable.pDescriptorRanges) {
                    return false;
                }
            }
        }
        return true;
    case D3D_ROOT_SIGNATURE_VERSION_1_2:
        if ((desc.Desc_1_2.NumParameters > 0u && !desc.Desc_1_2.pParameters) ||
            (desc.Desc_1_2.NumStaticSamplers > 0u && !desc.Desc_1_2.pStaticSamplers)) {
            return false;
        }
        if (desc.Desc_1_2.NumParameters <= kMaxSanitizableRootParameters) {
            for (UINT i = 0; i < desc.Desc_1_2.NumParameters; ++i) {
                const auto& p = desc.Desc_1_2.pParameters[i];
                if (p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
                    p.DescriptorTable.NumDescriptorRanges > 0u &&
                    !p.DescriptorTable.pDescriptorRanges) {
                    return false;
                }
            }
        }
        return true;
    default:
        // Let System32 d3d12.dll report its standard invalid-version diagnostic blob.
        return true;
    }
}

// ---------------------------------------------------------------------------
// Device Creation Parameters & Adapter Selection Helpers
// ---------------------------------------------------------------------------

HRESULT ValidateAndNormalizeCreateParams(
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pInput,
    D3D12XBOX_CREATE_DEVICE_PARAMETERS& outNormalized) noexcept
{
    outNormalized = {};
    if (!pInput) {
        outNormalized.Version = D3D12_SDK_VERSION;
        outNormalized.ProcessDebugFlags = D3D12XBOX_PROCESS_DEBUG_FLAG_NONE;
        outNormalized.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_COMMAND_QUEUE_RING_BYTES;
        outNormalized.pOffchipTessellationBuffer = 0ull;
        outNormalized.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_GRAPHICS_SCRATCH_MEMORY_BYTES;
        outNormalized.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_COMPUTE_SCRATCH_MEMORY_BYTES;
        outNormalized.DisableGeometryShaderAllocations = FALSE;
        outNormalized.DisableTessellationShaderAllocations = FALSE;
        outNormalized.DisableDXR = FALSE;
        outNormalized.DisableAutomaticDPBBBreakBatchEvents = FALSE;
        outNormalized.pDXRStackBuffer = 0ull;
        outNormalized.DXRStackBufferOverrideSizeBytes = 0u;
        outNormalized.CreateDeviceFlags = D3D12XBOX_CREATE_DEVICE_FLAG_NONE;
        outNormalized.AutoHDRPaperWhiteLevelNits = 0u;
        outNormalized.DisableAutomaticCommandSegmentChaining = FALSE;
        outNormalized.AmplificationShaderIndirectArgsBufferSize =
            D3D12XBOX_DEFAULT_AMPLIFICATION_INDIRECT_ARGS_BYTES;
        outNormalized.AmplificationShaderPayloadBufferSize =
            D3D12XBOX_DEFAULT_AMPLIFICATION_PAYLOAD_BYTES;
        return S_OK;
    }

    if (pInput->Version > D3D12XBOX_MAX_SUPPORTED_CREATE_VERSION) {
        return E_INVALIDARG;
    }

    D3D12XBOX_CREATE_DEVICE_PARAMETERS normalized = *pInput;
    if (normalized.Version == 0u) {
        normalized.Version = D3D12_SDK_VERSION;
    }

    // Normalize GDKX D3D12XBOX_DEFAULT_SIZE_BYTES sentinels to documented defaults
    // before checking size bounds and alignment.
    if (normalized.GraphicsCommandQueueRingSizeBytes == D3D12XBOX_DEFAULT_SIZE_BYTES) {
        normalized.GraphicsCommandQueueRingSizeBytes = D3D12XBOX_DEFAULT_COMMAND_QUEUE_RING_BYTES;
    }
    if (normalized.GraphicsScratchMemorySizeBytes == D3D12XBOX_DEFAULT_SIZE_BYTES) {
        normalized.GraphicsScratchMemorySizeBytes = D3D12XBOX_DEFAULT_GRAPHICS_SCRATCH_MEMORY_BYTES;
    }
    if (normalized.ComputeScratchMemorySizeBytes == D3D12XBOX_DEFAULT_SIZE_BYTES) {
        normalized.ComputeScratchMemorySizeBytes = D3D12XBOX_DEFAULT_COMPUTE_SCRATCH_MEMORY_BYTES;
    }
    if (normalized.AmplificationShaderIndirectArgsBufferSize == D3D12XBOX_DEFAULT_SIZE_BYTES) {
        normalized.AmplificationShaderIndirectArgsBufferSize =
            D3D12XBOX_DEFAULT_AMPLIFICATION_INDIRECT_ARGS_BYTES;
    }
    if (normalized.AmplificationShaderPayloadBufferSize == D3D12XBOX_DEFAULT_SIZE_BYTES) {
        normalized.AmplificationShaderPayloadBufferSize =
            D3D12XBOX_DEFAULT_AMPLIFICATION_PAYLOAD_BYTES;
    }

    constexpr UINT kSizeAlignMask = D3D12XBOX_DEVICE_SIZE_ALIGNMENT_BYTES - 1u;
    constexpr UINT kAmpAlignMask = D3D12XBOX_AMPLIFICATION_BUFFER_ALIGNMENT_BYTES - 1u;

    // GDKX requires GraphicsCommandQueueRingSizeBytes to be either the default
    // sentinel (4 MiB) or a 64 KiB aligned size of at least 128 KiB (0 is invalid).
    if (normalized.GraphicsCommandQueueRingSizeBytes < D3D12XBOX_MIN_COMMAND_QUEUE_RING_BYTES ||
        normalized.GraphicsCommandQueueRingSizeBytes > D3D12XBOX_MAX_COMMAND_QUEUE_RING_BYTES ||
        (normalized.GraphicsCommandQueueRingSizeBytes & kSizeAlignMask) != 0u) {
        return E_INVALIDARG;
    }
    if (normalized.GraphicsScratchMemorySizeBytes != 0u &&
        (normalized.GraphicsScratchMemorySizeBytes > D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES ||
         (normalized.GraphicsScratchMemorySizeBytes & kSizeAlignMask) != 0u)) {
        return E_INVALIDARG;
    }
    if (normalized.ComputeScratchMemorySizeBytes != 0u &&
        (normalized.ComputeScratchMemorySizeBytes > D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES ||
         (normalized.ComputeScratchMemorySizeBytes & kSizeAlignMask) != 0u)) {
        return E_INVALIDARG;
    }
    if (normalized.pDXRStackBuffer != 0ull && normalized.DXRStackBufferOverrideSizeBytes == 0u) {
        return E_INVALIDARG;
    }
    if (normalized.DXRStackBufferOverrideSizeBytes > D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES) {
        return E_INVALIDARG;
    }
    if (normalized.AmplificationShaderIndirectArgsBufferSize != 0u &&
        (normalized.AmplificationShaderIndirectArgsBufferSize > D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES ||
         (normalized.AmplificationShaderIndirectArgsBufferSize & kAmpAlignMask) != 0u)) {
        return E_INVALIDARG;
    }
    if (normalized.AmplificationShaderPayloadBufferSize != 0u &&
        (normalized.AmplificationShaderPayloadBufferSize > D3D12XBOX_MAX_SCRATCH_MEMORY_BYTES ||
         (normalized.AmplificationShaderPayloadBufferSize & kAmpAlignMask) != 0u)) {
        return E_INVALIDARG;
    }

    outNormalized = normalized;
    return S_OK;
}

HRESULT TryCreateDeviceWithFeatureLadder(
    PFN_D3D12_CREATE_DEVICE createDeviceFn,
    IUnknown* adapter,
    ComPtr<ID3D12Device>& outDevice,
    D3D_FEATURE_LEVEL& outFeatureLevel) noexcept
{
    constexpr std::array<D3D_FEATURE_LEVEL, 3> kFeatureLevels = {
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    HRESULT lastHr = E_FAIL;
    for (const D3D_FEATURE_LEVEL level : kFeatureLevels) {
        ComPtr<ID3D12Device> candidate;
        const HRESULT hr = createDeviceFn(
            adapter,
            level,
            __uuidof(ID3D12Device),
            reinterpret_cast<void**>(candidate.GetAddressOf()));
        if (SUCCEEDED(hr) && candidate) {
            outDevice = candidate;
            outFeatureLevel = level;
            return S_OK;
        }
        lastHr = hr;
    }
    return lastHr;
}

bool IsSoftwareAdapter(IUnknown* adapter) noexcept
{
    if (!adapter) {
        return false;
    }
    ComPtr<IDXGIAdapter1> adapter1;
    if (FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter1),
                                       reinterpret_cast<void**>(adapter1.GetAddressOf()))) ||
        !adapter1) {
        return false;
    }
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter1->GetDesc1(&desc))) {
        return false;
    }
    return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
}

HRESULT CreateDxgiFactory4(const DesktopRuntime& rt, ComPtr<IDXGIFactory4>& outFactory) noexcept
{
    if (rt.createDxgiFactory2) {
        const HRESULT hr = rt.createDxgiFactory2(
            0u,
            __uuidof(IDXGIFactory4),
            reinterpret_cast<void**>(outFactory.GetAddressOf()));
        if (SUCCEEDED(hr) && outFactory) {
            return S_OK;
        }
    }
    if (rt.createDxgiFactory1) {
        const HRESULT hr = rt.createDxgiFactory1(
            __uuidof(IDXGIFactory4),
            reinterpret_cast<void**>(outFactory.GetAddressOf()));
        if (SUCCEEDED(hr) && outFactory) {
            return S_OK;
        }
        return hr;
    }
    return FAILED(rt.dxgiLoadStatus) ? rt.dxgiLoadStatus : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
}

HRESULT CreateBestDesktopDevice(
    const DesktopRuntime& rt,
    IUnknown* suppliedAdapter,
    ComPtr<ID3D12Device>& outDevice,
    D3D_FEATURE_LEVEL& outFeatureLevel,
    bool& outIsWarp) noexcept
{
    outDevice.Reset();
    outFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    outIsWarp = false;

    if (suppliedAdapter) {
        const HRESULT hr = TryCreateDeviceWithFeatureLadder(
            rt.createDevice, suppliedAdapter, outDevice, outFeatureLevel);
        if (SUCCEEDED(hr)) {
            outIsWarp = IsSoftwareAdapter(suppliedAdapter);
        }
        return hr;
    }

    ComPtr<IDXGIFactory4> factory4;
    const HRESULT factoryHr = CreateDxgiFactory4(rt, factory4);
    HRESULT lastHr = factoryHr;

    if (SUCCEEDED(factoryHr) && factory4) {
        // Prefer high-performance hardware adapter via IDXGIFactory6 when available.
        ComPtr<IDXGIFactory6> factory6;
        const bool hasFactory6 =
            SUCCEEDED(factory4.As(&factory6)) && (factory6 != nullptr);

        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT enumHr = hasFactory6
                ? factory6->EnumAdapterByGpuPreference(
                      index,
                      DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                      __uuidof(IDXGIAdapter1),
                      reinterpret_cast<void**>(adapter.GetAddressOf()))
                : factory4->EnumAdapters1(index, adapter.GetAddressOf());
            if (enumHr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(enumHr) || !adapter) {
                lastHr = enumHr;
                break;
            }

            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) &&
                (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) {
                continue;
            }

            const HRESULT devHr = TryCreateDeviceWithFeatureLadder(
                rt.createDevice, adapter.Get(), outDevice, outFeatureLevel);
            if (SUCCEEDED(devHr) && outDevice) {
                outIsWarp = false;
                return S_OK;
            }
            lastHr = devHr;
        }

        // Headless / no-hardware fallback: automatic WARP software adapter.
        ComPtr<IDXGIAdapter1> warpAdapter;
        const HRESULT warpEnumHr = factory4->EnumWarpAdapter(
            __uuidof(IDXGIAdapter1),
            reinterpret_cast<void**>(warpAdapter.GetAddressOf()));
        if (SUCCEEDED(warpEnumHr) && warpAdapter) {
            const HRESULT warpDevHr = TryCreateDeviceWithFeatureLadder(
                rt.createDevice, warpAdapter.Get(), outDevice, outFeatureLevel);
            if (SUCCEEDED(warpDevHr) && outDevice) {
                outIsWarp = true;
                return S_OK;
            }
            lastHr = warpDevHr;
        } else {
            lastHr = warpEnumHr;
        }
    }

    // Final fallback if DXGI enumeration was unavailable: let D3D12 pick its default adapter.
    const HRESULT defaultHr = TryCreateDeviceWithFeatureLadder(
        rt.createDevice, nullptr, outDevice, outFeatureLevel);
    if (SUCCEEDED(defaultHr) && outDevice) {
        outIsWarp = false;
        return S_OK;
    }
    return FAILED(defaultHr) ? defaultHr : lastHr;
}

#if defined(__ID3D12DeviceRemovedExtendedDataSettings_INTERFACE_DEFINED__)
__declspec(noinline) bool SafeEnableDredSettings(
    PFN_D3D12_GET_DEBUG_INTERFACE getDebugInterfaceFn) noexcept
{
    if (!getDebugInterfaceFn) {
        return false;
    }
    ID3D12DeviceRemovedExtendedDataSettings* rawSettings = nullptr;
#if defined(__ID3D12DeviceRemovedExtendedDataSettings1_INTERFACE_DEFINED__)
    ID3D12DeviceRemovedExtendedDataSettings1* rawSettings1 = nullptr;
#endif
    bool enabled = false;
    __try {
#if defined(__ID3D12DeviceRemovedExtendedDataSettings1_INTERFACE_DEFINED__)
        const HRESULT hr1 = getDebugInterfaceFn(
            __uuidof(ID3D12DeviceRemovedExtendedDataSettings1),
            reinterpret_cast<void**>(&rawSettings1));
        if (SUCCEEDED(hr1) && rawSettings1) {
            rawSettings1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            rawSettings1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            rawSettings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            rawSettings = rawSettings1;
            enabled = true;
        }
#endif
        if (!enabled) {
            const HRESULT hr = getDebugInterfaceFn(
                __uuidof(ID3D12DeviceRemovedExtendedDataSettings),
                reinterpret_cast<void**>(&rawSettings));
            if (SUCCEEDED(hr) && rawSettings) {
                rawSettings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                rawSettings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                enabled = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        enabled = false;
    }
    if (rawSettings) {
        __try {
            rawSettings->Release();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return enabled;
}
#endif

__declspec(noinline) void TryWriteScarlettVirtualMemoryBounds(
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pParams,
    UINT64 lowest,
    UINT64 highest) noexcept
{
    if (!pParams) {
        return;
    }
    auto* raw = const_cast<unsigned char*>(reinterpret_cast<const unsigned char*>(pParams));
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(raw + 0x10u, &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT) {
        return;
    }
    constexpr DWORD kWritableProtects =
        PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
        (mbi.Protect & kWritableProtects) == 0u) {
        return;
    }
    __try {
        std::memcpy(raw + 0x10u, &lowest, sizeof(lowest));
        std::memcpy(raw + 0x18u, &highest, sizeof(highest));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------------------
// Optional GameInput IAT Hook & Module Handle
// ---------------------------------------------------------------------------

HMODULE g_d3d12XsSelfModule = nullptr;

void InstallOptionalGameInputIatHook() noexcept
{
    static std::once_flag s_once;
    std::call_once(s_once, []() {
        wchar_t envBuf[16]{};
        if (GetEnvironmentVariableW(L"PC_COMPAT_GAMEINPUT_DISABLE", envBuf, 16) == 1 && envBuf[0] == L'1') {
            return;
        }

        wchar_t dllPath[MAX_PATH]{};
        if (!g_d3d12XsSelfModule || GetModuleFileNameW(g_d3d12XsSelfModule, dllPath, MAX_PATH) == 0) return;
        wchar_t* slash = wcsrchr(dllPath, L'\\');
        if (!slash) return;
        wcscpy_s(slash + 1, static_cast<size_t>(MAX_PATH - (slash + 1 - dllPath)), L"GameInput.dll");

        HMODULE proxyMod = LoadLibraryW(dllPath);
        if (!proxyMod) {
            pc_compat::Trace("[pc_compat][gameinput] IAT hook skipped: failed to load GameInput.dll err=%lu", GetLastError());
            return;
        }
        FARPROC hookProc = GetProcAddress(proxyMod, "GameInputCreate");
        if (!hookProc) {
            pc_compat::Trace("[pc_compat][gameinput] IAT hook skipped: GameInputCreate not found");
            return;
        }

        HMODULE exeMod = pc_compat::runtime_context::TitleModule();
        if (!exeMod) return;
        auto* base = reinterpret_cast<uint8_t*>(exeMod);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return;
        const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!impDir.VirtualAddress || !impDir.Size) return;

        auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
        for (; desc->Name != 0; ++desc) {
            const char* modName = reinterpret_cast<const char*>(base + desc->Name);
            if (_stricmp(modName, "GameInput.dll") != 0) continue;
            auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(
                base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
            auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
            for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
                bool match = false;
                if (IMAGE_SNAP_BY_ORDINAL64(origThunk->u1.Ordinal)) {
                    match = (IMAGE_ORDINAL64(origThunk->u1.Ordinal) == 1);
                } else {
                    auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
                    match = (std::strcmp(reinterpret_cast<const char*>(byName->Name), "GameInputCreate") == 0);
                }
                if (match) {
                    DWORD oldProt = 0;
                    if (VirtualProtect(&iatThunk->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &oldProt)) {
                        iatThunk->u1.Function = reinterpret_cast<ULONGLONG>(hookProc);
                        VirtualProtect(&iatThunk->u1.Function, sizeof(ULONGLONG), oldProt, &oldProt);
                        pc_compat::Trace("[pc_compat][gameinput] IAT hook installed GameInput.dll!GameInputCreate -> %p", hookProc);
                    }
                    return;
                }
            }
        }
        pc_compat::Trace("[pc_compat][gameinput] IAT hook: GameInput.dll import entry not found in host exe");
    });
}

// ---------------------------------------------------------------------------
// Internal Export Implementations
// ---------------------------------------------------------------------------

HRESULT ConfigureVirtualMemory(
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pParams)
{
    D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS normalized = DefaultVirtualMemoryParameters();
    UINT version{};
    if (pParams) std::memcpy(&version, pParams, sizeof(version));

    if (pParams && version == 0u) {
        // The observed Scarlett boot caller initializes eight DWORDs and writes
        // ceil(maxReservationBytes / 16 GiB) + 2 at +4. Interpret this input
        // separately from the versioned desktop test/configuration layout, and
        // populate the +0x10/+0x18 GPU VA range outputs with user-space bounds.
        std::array<UINT, 8> request{};
        std::memcpy(request.data(), pParams, sizeof(request));
        if (request[3] != 0u) {
            return E_INVALIDARG;
        }
        constexpr UINT64 reservationUnit = 16ULL * 1024 * 1024 * 1024;
        constexpr UINT bootOverheadUnits = 2;
        const UINT units = request[1];
        if (units != 0u) {
            if (units <= bootOverheadUnits ||
                units - bootOverheadUnits > D3D12XBOX_MAX_SINGLE_VA_POOL_BYTES / reservationUnit) {
                return E_INVALIDARG;
            }
            normalized.GraphicsVaPoolSizeBytes = (units - bootOverheadUnits) * reservationUnit;
        }
        SYSTEM_INFO sysInfo{};
        GetSystemInfo(&sysInfo);
        const UINT64 lowestGpuVa = reinterpret_cast<UINT64>(sysInfo.lpMinimumApplicationAddress);
        const UINT64 highestGpuVa = reinterpret_cast<UINT64>(sysInfo.lpMaximumApplicationAddress);
        TryWriteScarlettVirtualMemoryBounds(pParams, lowestGpuVa, highestGpuVa);
    } else if (pParams) {
        if (version != D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION) {
            return E_INVALIDARG;
        }
        if ((pParams->Flags & ~kKnownVirtualMemoryFlagsMask) != 0u) {
            return E_INVALIDARG;
        }

        UINT64 pageSize = pParams->PageSizeBytes;
        if (pageSize == 0ULL) {
            pageSize = (pParams->Flags & D3D12XBOX_VIRTUAL_MEMORY_FLAG_USE_LARGE_PAGES) != 0u
                ? D3D12XBOX_PAGE_SIZE_2MB
                : D3D12XBOX_PAGE_SIZE_64KB;
        } else if (!IsValidPageSize(pageSize)) {
            return E_INVALIDARG;
        }

        UINT64 graphicsPool = 0ULL;
        UINT64 computePool = 0ULL;
        UINT64 sharedPool = 0ULL;
        if (!ValidateAndNormalizeVaPool(
                pParams->GraphicsVaPoolSizeBytes,
                D3D12XBOX_DEFAULT_GRAPHICS_VA_POOL_BYTES,
                pageSize,
                graphicsPool) ||
            !ValidateAndNormalizeVaPool(
                pParams->ComputeVaPoolSizeBytes,
                D3D12XBOX_DEFAULT_COMPUTE_VA_POOL_BYTES,
                pageSize,
                computePool) ||
            !ValidateAndNormalizeVaPool(
                pParams->SharedVaPoolSizeBytes,
                D3D12XBOX_DEFAULT_SHARED_VA_POOL_BYTES,
                pageSize,
                sharedPool)) {
            return E_INVALIDARG;
        }

        // Overflow-safe total VA pool ceiling check.
        if (graphicsPool > D3D12XBOX_MAX_TOTAL_VA_POOL_BYTES ||
            computePool > D3D12XBOX_MAX_TOTAL_VA_POOL_BYTES - graphicsPool ||
            sharedPool > D3D12XBOX_MAX_TOTAL_VA_POOL_BYTES - graphicsPool - computePool) {
            return E_INVALIDARG;
        }

        normalized.Version = D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS_VERSION;
        normalized.Flags = pParams->Flags;
        normalized.PageSizeBytes = pageSize;
        normalized.GraphicsVaPoolSizeBytes = graphicsPool;
        normalized.ComputeVaPoolSizeBytes = computePool;
        normalized.SharedVaPoolSizeBytes = sharedPool;
    }

    auto& store = VmStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.current = normalized;
    return S_OK;
}

HRESULT CreateXboxDevice(
    IUnknown* pAdapter,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
    REFIID riid,
    void** ppvDevice)
{
    if (!ppvDevice) {
        return E_POINTER;
    }
    *ppvDevice = nullptr;

    D3D12XBOX_CREATE_DEVICE_PARAMETERS normalizedParams{};
    const HRESULT paramHr = ValidateAndNormalizeCreateParams(pParameters, normalizedParams);
    if (FAILED(paramHr)) {
        return paramHr;
    }

    const auto& rt = Runtime();
    if (!rt.createDevice) {
        return rt.D3D12UnavailableStatus();
    }

    // Hard override: PC_COMPAT_D3D12_DEBUG=0 clears the title's debug flag so benchmark/playtest
    // runs never load d3d12SDKLayers.dll even when the title sets D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG.
    bool debugExplicitlyDisabled = false;
    {
        wchar_t debugEnv[8]{};
        const DWORD debugEnvLen = GetEnvironmentVariableW(
            L"PC_COMPAT_D3D12_DEBUG", debugEnv, static_cast<DWORD>(std::size(debugEnv)));
        if (debugEnvLen == 1u && debugEnv[0] == L'0') {
            debugExplicitlyDisabled = true;
            normalizedParams.ProcessDebugFlags = static_cast<D3D12XBOX_PROCESS_DEBUG_FLAGS>(
                static_cast<UINT>(normalizedParams.ProcessDebugFlags) &
                ~static_cast<UINT>(D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG));
        }
    }

    // Best-effort enable Desktop D3D12 debug layer if requested; ignore if Graphics Tools is absent.
    if (!debugExplicitlyDisabled &&
        ((normalizedParams.ProcessDebugFlags & D3D12XBOX_PROCESS_DEBUG_FLAG_DEBUG) != 0u ||
         Enabled(L"PC_COMPAT_D3D12_DEBUG")) &&
        rt.getDebugInterface) {
        ComPtr<ID3D12Debug> debugController;
        if (SUCCEEDED(rt.getDebugInterface(
                __uuidof(ID3D12Debug),
                reinterpret_cast<void**>(debugController.GetAddressOf()))) &&
            debugController) {
            debugController->EnableDebugLayer();
        }
    }

#if defined(__ID3D12DeviceRemovedExtendedDataSettings_INTERFACE_DEFINED__)
    // Frame telemetry is used during play. Force DRED only for an explicit device-removal investigation.
    if (DredDiagnosticsEnabled() && rt.getDebugInterface &&
        SafeEnableDredSettings(rt.getDebugInterface)) {
        SetDredSettingsActive(true);
        pc_compat::Trace("[pc_compat][dred] enabled auto-breadcrumbs and page-fault reporting");
    }
#endif
    {
        const auto tdr = QueryTdrRegistrySettings();
        pc_compat::Trace(
            "[pc_compat][diag_init] dred_env=%u dred_settings_active=%u sync_diag_enabled=%u "
            "tdr(queried=%u level=%s:%lu delay=%s:%lu ddiDelay=%s:%lu)",
            DredDiagnosticsEnabled() ? 1u : 0u,
            IsDredSettingsActive() ? 1u : 0u,
            IsEffectiveSyncDiagEnabled() ? 1u : 0u,
            tdr.queried ? 1u : 0u,
            tdr.hasTdrLevel ? "set" : "default", static_cast<unsigned long>(tdr.tdrLevel),
            tdr.hasTdrDelay ? "set" : "default", static_cast<unsigned long>(tdr.tdrDelay),
            tdr.hasTdrDdiDelay ? "set" : "default", static_cast<unsigned long>(tdr.tdrDdiDelay));
    }

    ComPtr<ID3D12Device> desktopDevice;
    D3D_FEATURE_LEVEL negotiatedLevel = D3D_FEATURE_LEVEL_11_0;
    bool isWarp = false;
    const HRESULT createHr = CreateBestDesktopDevice(
        rt, pAdapter, desktopDevice, negotiatedLevel, isWarp);
    if (FAILED(createHr) || !desktopDevice) {
        return FAILED(createHr) ? createHr : E_FAIL;
    }

    // Cache misses fall back to pipeline creation. Logging each miss through
    // the debugger makes normal PSO warmup stall on cold or partial caches.
    {
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (SUCCEEDED(desktopDevice.As(&infoQueue)) && infoQueue) {
            D3D12_MESSAGE_ID denyIds[] = {
                D3D12_MESSAGE_ID_LOADPIPELINE_NAMENOTFOUND,
                static_cast<D3D12_MESSAGE_ID>(989),
            };
            D3D12_INFO_QUEUE_FILTER filter{};
            filter.DenyList.NumIDs = static_cast<UINT>(std::size(denyIds));
            filter.DenyList.pIDList = denyIds;
            infoQueue->AddStorageFilterEntries(&filter);
            // Device creation is a cold path. Read this opt-in at creation
            // so a previous device with tracing disabled does not suppress it.
            if (EnabledUncached(L"PC_COMPAT_D3D12_TRACE_BARRIER_ORIGIN")) {
                EnsureBarrierOriginCallback(*desktopDevice.Get(), *infoQueue.Get());
            }
        }
    }

    if (normalizedParams.Version == D3D12XBOX_SCARLETT_CREATE_VERSION &&
        IsEqualIID(riid, __uuidof(ID3D12Device11))) {
        device_detail::NativeDeviceCacheLease nativeCacheLease;
        const HRESULT leaseHr = nativeCacheLease.Acquire(desktopDevice);
        if (FAILED(leaseHr)) {
            return leaseHr;
        }
        std::shared_ptr<pc_compat::ScarlettResourceAddressRegistry> resourceRegistry;
        std::shared_ptr<pc_compat::ScarlettDescriptorBridge> descriptors;
        std::shared_ptr<pipeline_binding::GraphicsPipelineRegistry> pipelineRegistry;
        std::shared_ptr<pc_compat::scarlett_compute::ComputePipelineRegistry> computeRegistry;
        std::shared_ptr<pc_compat::scarlett_compute::RootSignatureCatalog> rootSignatureCatalog;
        std::vector<ComPtr<ID3D12RootSignature>> primedStaticSamplerRoots;
        try {
            computeRegistry = std::make_shared<pc_compat::scarlett_compute::ComputePipelineRegistry>();
            rootSignatureCatalog = std::make_shared<pc_compat::scarlett_compute::RootSignatureCatalog>();
            auto& pack = pc_compat::translated_shader_cache::PackCache::DefaultInstance();
            HRESULT primeHr = E_FAIL;
            if (pack.IsLoaded()) {
                primeHr = pack.PrimeStaticSamplers(desktopDevice.Get(), primedStaticSamplerRoots);
                pc_compat::Trace("[pc_compat][static-sampler-prime] count=%zu hr=0x%08lX",
                    primedStaticSamplerRoots.size(), static_cast<unsigned long>(primeHr));
            }
            resourceRegistry = pc_compat::ScarlettResourceAddressRegistry::Create();
            if (!resourceRegistry) {
                return E_OUTOFMEMORY;
            }
            descriptors = std::make_shared<pc_compat::ScarlettDescriptorBridge>(desktopDevice.Get(), resourceRegistry);
            if (pack.IsLoaded()) {
                descriptors->SetTranslatedHeapLayout(pack.Header().viewHeapLimit, pack.Header().rawViewsBase);
            }
            pipelineRegistry = std::make_shared<pipeline_binding::GraphicsPipelineRegistry>();
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        auto srvBacking = pc_compat::ScarlettSrvBackingResolver::Create(desktopDevice.Get(), resourceRegistry);
        if (!srvBacking) {
            return E_OUTOFMEMORY;
        }
        auto umaUploader = pc_compat::ScarlettUmaUploader::Create(desktopDevice.Get());
        auto addressRanges = std::make_shared<pc_compat::ScarlettAddressRangeTable>();
        if (!umaUploader) {
            return E_OUTOFMEMORY;
        }
        const CachedDeviceFeatures cachedFeatures = CachedDeviceFeatures::Query(desktopDevice.Get());
        std::shared_ptr<pc_compat::PhysicalMemoryAccount> physicalAccount;
        try {
            physicalAccount = std::make_shared<pc_compat::PhysicalMemoryAccount>();
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        {
            pc_compat::PhysicalMemoryAccount::AdapterMemoryConfig accountConfig{};
            accountConfig.isUma = cachedFeatures.isUma;
            accountConfig.isCacheCoherentUma = cachedFeatures.isCacheCoherentUma;
            accountConfig.gpuUploadHeapSupported = cachedFeatures.gpuUploadHeapSupported;
            accountConfig.dedicatedVideoMemoryBytes = cachedFeatures.dedicatedVideoMemoryBytes;
            accountConfig.sharedSystemMemoryBytes = cachedFeatures.sharedSystemMemoryBytes;
            physicalAccount->Initialize(accountConfig);
        }
        pc_compat::PhysicalMemoryAccount::SetPrimaryAccount(physicalAccount);
        pc_compat::uma_upload::RegisterAsyncImmediateUploader(umaUploader);
        srvBacking->SetTextureUploader(&pc_compat::ScarlettUmaUploader::UploadTextureCallback, umaUploader.get());
        srvBacking->SetPhysicalAccount(physicalAccount);
        srvBacking->SetLazyWorldTextures(true);
        std::shared_ptr<ActivePassSharedState> activePassShared;
        std::shared_ptr<pc_compat::ScarlettIndirectClampPass> indirectClampPass;
        {
            if (descriptors) {
                resourceRegistry->SetVaMutationCallback(
                    [](void* ctx, UINT64 baseAddress, UINT64 spanBytes, bool isClear) noexcept {
                        if (auto* bridge = static_cast<pc_compat::ScarlettDescriptorBridge*>(ctx)) {
                            bridge->NotifyRegistryVaMutated(baseAddress, spanBytes, isClear);
                        }
                    },
                    descriptors.get());
                descriptors->SetCpuCopyMirrorEnabled(true);
                descriptors->SetCbvRestageCallback(
                    [](void* ctx, UINT64 titleAddr, UINT titleSizeBytes,
                       D3D12_CONSTANT_BUFFER_VIEW_DESC& outDesc,
                       pc_compat::ScarlettDescriptorBridge::CbvSnapshotPtr& snapshot) noexcept -> HRESULT {
                        auto* backing = static_cast<pc_compat::ScarlettSrvBackingResolver*>(ctx);
                        return backing ? backing->StageConstantBufferView(titleAddr, titleSizeBytes, outDesc, snapshot) : E_FAIL;
                    },
                    srvBacking.get());
                descriptors->SetDeferredUmaTexMaterializeCallback(
                    [](void* ctx,
                       const pc_compat::ScarlettDescriptorBridge::DeferredUmaTexMirrorDesc& mirrorDesc,
                       bool allowCreate,
                       ComPtr<ID3D12Resource>& outResource,
                       D3D12_SHADER_RESOURCE_VIEW_DESC& outSrvDesc) noexcept -> HRESULT {
                        outResource.Reset();
                        outSrvDesc = {};
                        auto* backing = static_cast<pc_compat::ScarlettSrvBackingResolver*>(ctx);
                        if (!backing) {
                            return E_FAIL;
                        }
                        pc_compat::DeferredUmaTextureDesc d{};
                        d.isDeferred = true;
                        d.titleAddr = mirrorDesc.titleAddr;
                        d.backingBytes = mirrorDesc.backingBytes;
                        d.scarlettDesc = mirrorDesc.scarlettDesc;
                        d.createFmt = mirrorDesc.createFmt;
                        d.viewFmt = mirrorDesc.viewFmt;
                        d.expectedDim = mirrorDesc.expectedDim;
                        d.viewDim = mirrorDesc.viewDim;
                        d.width = mirrorDesc.width;
                        d.height = mirrorDesc.height;
                        d.depthOrArray = mirrorDesc.depthOrArray;
                        d.mipLevels = mirrorDesc.mipLevels;
                        d.mostDetailedMip = mirrorDesc.mostDetailedMip;
                        d.srvMipLevels = mirrorDesc.srvMipLevels;
                        d.minResidentMip = mirrorDesc.minResidentMip;
                        d.minLodClamp = mirrorDesc.minLodClamp;
                        d.shader4ComponentMapping = mirrorDesc.shader4ComponentMapping;
                        const HRESULT matHr = allowCreate
                            ? backing->MaterializeDeferredUmaTextureAndUpload(d, outResource)
                            : backing->LookupDeferredUmaTexture(d, outResource);
                        if (matHr != S_OK || !outResource) {
                            outResource.Reset();
                            return FAILED(matHr) ? matHr : S_FALSE;
                        }
                        if (!backing->BuildSrvDescForDeferredUmaTexture(d, outResource.Get(), outSrvDesc)) {
                            outResource.Reset();
                            return E_FAIL;
                        }
                        return S_OK;
                    },
                    srvBacking.get());
                descriptors->SetBindlessBufferUmaFilterCallback(
                    [](void* ctx, ID3D12Resource* resource) noexcept -> bool {
                        if (!resource) {
                            return false;
                        }
                        if (pc_compat::GpuWrittenResourceTracker::Instance().IsWholeResourceWritten(resource)) {
                            return false;
                        }
                        auto* reg = static_cast<pc_compat::ScarlettResourceAddressRegistry*>(ctx);
                        if (reg) {
                            pc_compat::ScarlettResourceAddressRegistry::SpanMetadata meta{};
                            if (!reg->TryPeekByNativeMetadata(resource, meta) ||
                                meta.baseAddress == 0ull || meta.backingBytes == 0ull) {
                                return false;
                            }
                        }
                        if (pc_compat::d3d12_internal::IsUmaBufferKnownSkipForBindless(resource)) {
                            return false;
                        }
                        return true;
                    },
                    resourceRegistry.get());
                RegisterTelemetryDescriptorBridge(descriptors);
            }
            try {
                activePassShared = std::make_shared<ActivePassSharedState>();
            } catch (...) {
            }
            indirectClampPass = translated_gfx_detail::AcquireDeviceIndirectClampPass(desktopDevice.Get());
        }
        std::shared_ptr<ResourceLifecycleState> lifecycleState;
        try {
            lifecycleState = std::make_shared<ResourceLifecycleState>(*desktopDevice.Get(), resourceRegistry);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        lifecycleState->vramBudget = physicalAccount;
        lifecycleState->descriptors = descriptors;
        lifecycleState->activePassShared = activePassShared;
        lifecycleState->srvBacking = srvBacking;

        pc_compat::Trace("[pc_compat] Scarlett runtime diagnostics translatedOnly=%u indirectClamp=%u lazyTex=%u uma=%u ccUma=%u vramMB=%llu sharedMB=%llu",
            1u, indirectClampPass ? 1u : 0u,
            srvBacking->LazyWorldTextures() ? 1u : 0u,
            cachedFeatures.isUma ? 1u : 0u,
            cachedFeatures.isCacheCoherentUma ? 1u : 0u,
            static_cast<unsigned long long>(cachedFeatures.dedicatedVideoMemoryBytes / (1024ull * 1024ull)),
            static_cast<unsigned long long>(cachedFeatures.sharedSystemMemoryBytes / (1024ull * 1024ull)));
        auto* view = new (std::nothrow) ScarlettDevice{
            pc_compat::d3d12_internal::GetScarlettDeviceVTable(),
            0u, 1u, 0ull, 0x1u, {},
            std::move(desktopDevice),
            std::move(nativeCacheLease),
            std::make_shared<pc_compat::ScarlettFrameTiming>(pc_compat::SelectScarlettFrameTimingMode()),
            std::move(descriptors), std::move(pipelineRegistry),
            std::move(computeRegistry), std::move(rootSignatureCatalog),
            std::move(resourceRegistry), std::move(umaUploader), std::move(addressRanges), std::move(srvBacking),
            std::move(activePassShared),
            cachedFeatures, std::move(physicalAccount), std::move(lifecycleState), std::move(indirectClampPass),
            std::move(primedStaticSamplerRoots)};
        if (!view) {
            return E_OUTOFMEMORY;
        }
        if (view->srvBacking && view->lifecycleState) {
            view->srvBacking->SetTextureEvictionCallback(
                [](void* ctx, ID3D12Resource* resource) {
                    if (!ctx || !resource) {
                        return;
                    }
                    auto* state = static_cast<ResourceLifecycleState*>(ctx);
                    if (auto descs = state->descriptors.lock()) {
                        descs->ForgetMirroredResource(
                            resource, /*allowComDeref=*/true, /*enqueueRebind=*/false);
                    }
                    if (auto shared = state->activePassShared.lock()) {
                        shared->PurgeResource(resource);
                    }
                },
                view->lifecycleState.get());
            view->srvBacking->SetLiveNativeViewCountsCallback(
                [](void* ctx, const ID3D12Resource* resource,
                   uint32_t& outDirectCount, uint32_t& outTotalCount) noexcept -> bool {
                    outDirectCount = 0u;
                    outTotalCount = 0u;
                    if (!ctx || !resource) {
                        return false;
                    }
                    auto* state = static_cast<ResourceLifecycleState*>(ctx);
                    if (auto descs = state->descriptors.lock()) {
                        descs->QueryLiveNativeViewCounts(resource, outDirectCount, outTotalCount);
                        return true;
                    }
                    return false;
                },
                view->lifecycleState.get());
        }
        // Start historical compute/graphics PSO cache prewarm immediately at
        // device creation so warm .psolib entries materialize during splash,
        // Bink2 logos, and menus well before entering 3D gameplay.
        if (pc_compat::translated_shader_cache::PackCache::DefaultInstance().IsLoaded()) {
            if (auto* fastState = device_detail::GetOrCreateDeviceFastState(view)) {
                (void)fastState->psoState->EnsureTranslatedCompiler(view->desktop.Get(), nullptr);
            }
        }
        *ppvDevice = view;
        pc_compat::Trace("[pc_compat] D3D12XboxCreateDevice selected the Scarlett 0x%08X device ABI",
                         normalizedParams.Version);
        return S_OK;
    }

    if (IsEqualIID(riid, IID_ID3D12XboxDeviceCompat) || IsEqualIID(riid, IID_ID3D12DeviceX)) {
        const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS vmSnapshot = SnapshotVirtualMemoryConfig();
        XboxDeviceProxy* proxy = new (std::nothrow) XboxDeviceProxy(
            std::move(desktopDevice),
            normalizedParams,
            vmSnapshot,
            negotiatedLevel,
            isWarp);
        if (!proxy) {
            return E_OUTOFMEMORY;
        }
        *ppvDevice = static_cast<ID3D12XboxDeviceCompat*>(proxy);
        return S_OK;
    }

    const HRESULT qiHr = desktopDevice->QueryInterface(riid, ppvDevice);
    if (FAILED(qiHr)) {
        *ppvDevice = nullptr;
    }
    return qiHr;
}

} // namespace
} // namespace pc_compat::d3d12_internal

// ---------------------------------------------------------------------------
// DLL Entry Point
// ---------------------------------------------------------------------------

BOOL WINAPI DllMain(HINSTANCE hInstance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        pc_compat::d3d12_internal::g_d3d12XsSelfModule = hInstance;
        DisableThreadLibraryCalls(hInstance);
    } else if (pc_compat::d3d12_internal::cmdlist_telemetry::shutdown_detail::IsProcessTerminationDetach(
                   reason, reserved)) {
        // The CRT runs its exit table after user DllMain. Only set a marker.
        pc_compat::d3d12_internal::cmdlist_telemetry::NoteProcessTermination();
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// Exported Xbox ABI and explicit host services (d3d12_xs.def)
// ---------------------------------------------------------------------------

// A real host warm worker uses the same runtime, adapter selection, sampler
// initialization and asynchronous PSO compiler as the title, without loading
// the title executable or creating a Scarlett proxy device.
static HRESULT RunHostPrewarm(const wchar_t* manifest, bool graphics) noexcept
try
{
    using namespace pc_compat::d3d12_internal;
    using namespace pc_compat::translated_shader_cache;
    if (!manifest || !*manifest) return E_INVALIDARG;
    // These process-local settings belong to the dedicated prewarm worker.
    // Gameplay keeps the regular high-performance device selection path.
    wchar_t operation[16]{};
    const DWORD operationLength = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HOST_PREWARM_MODE", operation, static_cast<DWORD>(std::size(operation)));
    HostComputePrewarmMode mode = HostComputePrewarmMode::Warm;
    if (operationLength != 0u) {
        if (graphics || operationLength >= std::size(operation)) return E_INVALIDARG;
        const std::wstring_view value(operation, operationLength);
        if (value == L"inspect") mode = HostComputePrewarmMode::Inspect;
        else if (value == L"force") mode = HostComputePrewarmMode::Force;
        else if (value == L"force-save") mode = HostComputePrewarmMode::ForceSave;
        else return E_INVALIDARG;
    }
    const auto& rt = Runtime();
    if (!rt.createDevice) return rt.D3D12UnavailableStatus();
    wchar_t adapterName[16]{};
    const DWORD adapterLength = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HOST_PREWARM_ADAPTER", adapterName, static_cast<DWORD>(std::size(adapterName)));
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    if (adapterLength != 0u) {
        if (adapterLength >= std::size(adapterName)) return E_INVALIDARG;
        const std::wstring_view selection(adapterName, adapterLength);
        Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
        HRESULT adapterHr = CreateDxgiFactory4(rt, factory);
        if (FAILED(adapterHr)) return adapterHr;
        if (selection == L"warp") {
            adapterHr = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
        } else {
            uint64_t index = 0u;
            for (const wchar_t digit : selection) {
                if (digit < L'0' || digit > L'9') return E_INVALIDARG;
                index = index * 10u + static_cast<unsigned>(digit - L'0');
                if (index > UINT_MAX) return E_INVALIDARG;
            }
            adapterHr = factory->EnumAdapters1(static_cast<UINT>(index), adapter.GetAddressOf());
        }
        if (FAILED(adapterHr) || !adapter) return FAILED(adapterHr) ? adapterHr : E_FAIL;
    }
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    D3D_FEATURE_LEVEL level{};
    bool warp = false;
    HRESULT hr = CreateBestDesktopDevice(rt, adapter.Get(), device, level, warp);
    if (FAILED(hr) || !device) return FAILED(hr) ? hr : E_FAIL;
    ScopedDeviceTranslationCacheCleanup cacheCleanup(device.Get());
    auto& pack = PackCache::DefaultInstance();
    if (!pack.IsLoaded()) return E_FAIL;
    std::vector<Microsoft::WRL::ComPtr<ID3D12RootSignature>> samplerRoots;
    hr = pack.PrimeStaticSamplers(device.Get(), samplerRoots);
    if (FAILED(hr)) return hr;
    wchar_t staticSamplerDisk[2]{};
    const bool requireStaticSamplerDisk = GetEnvironmentVariableW(
        L"PC_COMPAT_D3D12_HOST_PREWARM_STATIC_SAMPLER_DISK", staticSamplerDisk,
        static_cast<DWORD>(std::size(staticSamplerDisk))) == 1u && staticSamplerDisk[0] == L'1';
    hr = graphics
        ? pc_compat::translated_gfx::RunHostGraphicsPrewarm(device.Get(), pack, std::filesystem::path(manifest))
        : RunHostComputePrewarm(device.Get(), pack, std::filesystem::path(manifest), mode,
                                requireStaticSamplerDisk);
    // The sampler roots and per-device caches are destroyed before the
    // native device. Its teardown may finish persisting the driver cache.
    return hr;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

extern "C" HRESULT WINAPI BoxPcXsPrewarmComputeV1(const wchar_t* manifest) noexcept
{
    return RunHostPrewarm(manifest, false);
}

extern "C" HRESULT WINAPI BoxPcXsPrewarmGraphicsV1(const wchar_t* manifest) noexcept
{
    return RunHostPrewarm(manifest, true);
}

// Report only index metadata. Listing targets must work without an adapter
// and must use the same parser, fingerprint and feature policy as gameplay.
extern "C" HRESULT WINAPI BoxPcXsListPrewarmPackV1(const wchar_t* output) noexcept
try
{
    using namespace pc_compat::translated_shader_cache;
    if (!output || !*output) return E_INVALIDARG;
    auto& pack = PackCache::DefaultInstance();
    if (!pack.IsLoaded() || pack.PackFingerprint() == 0u) return E_FAIL;
    std::ofstream report(std::filesystem::path(output), std::ios::binary | std::ios::trunc);
    if (!report) return E_FAIL;
    report << "PACK_FINGERPRINT " << pack.PackFingerprint() << '\n';
    for (size_t i = 0; i < pack.EntryCount(); ++i) {
        const auto& entry = pack.EntryAt(i);
        if (entry.stage != static_cast<uint32_t>(Stage::Compute) ||
            (entry.featureMask & kTranslatedComputeCreationRejectMask) != 0u) continue;
        report << "TARGET " << pc_compat::translated_gfx::warm::Hex(entry.sourceSha256) << ' '
            << entry.recordSize << ' ' << ((entry.featureMask & kFeatStaticSamplers) != 0u) << '\n';
    }
    report.close();
    return report ? S_OK : E_FAIL;
}
catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
catch (...) { return E_FAIL; }

extern "C" BOOL WINAPI BoxPcXsIsMenuPrewarmHoldingInputV1() noexcept
{
    return pc_compat::translated_shader_cache::MenuPrewarmCoordinator::Global().IsHoldingInput()
        ? TRUE : FALSE;
}

HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* pRootSignature,
    ID3DBlob** ppBlob,
    ID3DBlob** ppErrorBlob)
{
    const auto& rt = pc_compat::d3d12_internal::Runtime();
    if (!rt.serializeRootSignature) {
        if (ppBlob) {
            *ppBlob = nullptr;
        }
        if (ppErrorBlob) {
            *ppErrorBlob = nullptr;
        }
        return rt.D3D12UnavailableStatus();
    }

    if (!pRootSignature || !ppBlob) {
        return rt.serializeRootSignature(pRootSignature, ppBlob, ppErrorBlob);
    }

    *ppBlob = nullptr;
    if (ppErrorBlob) {
        *ppErrorBlob = nullptr;
    }

    if (!pc_compat::d3d12_internal::HasValidRootSignaturePointers(*pRootSignature)) {
        return E_INVALIDARG;
    }

    // Fast-path: strip Xbox-only high flag bits up front so valid Xbox root signatures
    // serialize in a single D3D12 call without paying a failed first-attempt round-trip.
    pc_compat::d3d12_internal::SanitizedRootSignatureStorage sanitized;
    const bool preSanitized =
        pc_compat::d3d12_internal::BuildSanitizedRootSignatureCopy(*pRootSignature, sanitized);
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* descToSerialize =
        preSanitized ? &sanitized.desc : pRootSignature;

    Microsoft::WRL::ComPtr<ID3DBlob> firstBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> firstError;
    const HRESULT firstHr = rt.serializeRootSignature(
        descToSerialize,
        firstBlob.GetAddressOf(),
        ppErrorBlob ? firstError.GetAddressOf() : nullptr);
    if (SUCCEEDED(firstHr)) {
        *ppBlob = firstBlob.Detach();
        if (ppErrorBlob) {
            *ppErrorBlob = firstError.Detach();
        }
        return firstHr;
    }

    if (ppErrorBlob) {
        *ppErrorBlob = firstError.Detach();
    }
    return firstHr;
}

HRESULT WINAPI D3D12CreateRootSignatureDeserializer(
    LPCVOID pSrcData,
    SIZE_T SrcDataSizeInBytes,
    REFIID pRootSignatureDeserializerInterface,
    void** ppRootSignatureDeserializer)
{
    if (ppRootSignatureDeserializer) {
        *ppRootSignatureDeserializer = nullptr;
    }
    if (!pSrcData || SrcDataSizeInBytes == 0u || !ppRootSignatureDeserializer) {
        return E_INVALIDARG;
    }
    const auto& rt = pc_compat::d3d12_internal::Runtime();
    if (rt.createRootSignatureDeserializer) {
        const HRESULT firstHr = rt.createRootSignatureDeserializer(
            pSrcData,
            SrcDataSizeInBytes,
            pRootSignatureDeserializerInterface,
            ppRootSignatureDeserializer);
        if (SUCCEEDED(firstHr)) {
            return firstHr;
        }
        const HRESULT retryHr = pc_compat::d3d12_internal::TryCreateSanitizedRootSignatureDeserializer(
            rt,
            pSrcData,
            SrcDataSizeInBytes,
            pRootSignatureDeserializerInterface,
            ppRootSignatureDeserializer);
        if (SUCCEEDED(retryHr)) {
            return retryHr;
        }
        return firstHr;
    }

    if (ppRootSignatureDeserializer) {
        *ppRootSignatureDeserializer = nullptr;
    }
    return rt.D3D12UnavailableStatus();
}

extern "C" HRESULT WINAPI D3D12ConfigureVirtualMemoryX(
    const D3D12XBOX_VIRTUAL_MEMORY_PARAMETERS* pParams)
{
    pc_compat::d3d12_internal::InstallOptionalGameInputIatHook();
    pc_compat::TraceWords("D3D12ConfigureVirtualMemoryX", pParams);
    const HRESULT hr = pc_compat::d3d12_internal::ConfigureVirtualMemory(pParams);
    pc_compat::Trace("[pc_compat] D3D12ConfigureVirtualMemoryX -> 0x%08lX", static_cast<DWORD>(hr));
    return hr;
}

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(
    IUnknown* pAdapter,
    const D3D12XBOX_CREATE_DEVICE_PARAMETERS* pParameters,
    REFIID riid,
    void** ppvDevice)
{
    pc_compat::TraceWords("D3D12XboxCreateDevice", pParameters);
    const HRESULT hr = pc_compat::d3d12_internal::CreateXboxDevice(pAdapter, pParameters, riid, ppvDevice);
    pc_compat::Trace("[pc_compat] D3D12XboxCreateDevice -> 0x%08lX", static_cast<DWORD>(hr));
    return hr;
}

static_assert(std::is_same_v<decltype(&D3D12SerializeVersionedRootSignature),
                             PFN_D3D12_SERIALIZE_VERSIONED_ROOT_SIGNATURE>);
static_assert(std::is_same_v<decltype(&D3D12CreateRootSignatureDeserializer),
                             PFN_D3D12_CREATE_ROOT_SIGNATURE_DESERIALIZER>);
static_assert(std::is_same_v<decltype(&D3D12ConfigureVirtualMemoryX),
                             PFN_D3D12_CONFIGURE_VIRTUAL_MEMORY_X>);
static_assert(std::is_same_v<decltype(&D3D12XboxCreateDevice),
                             PFN_D3D12_XBOX_CREATE_DEVICE>);

extern "C" HRESULT WINAPI BoxPcXsTagUpscalerResourceV1(
    ID3D12Device* device, ID3D12Resource* resource) noexcept
{
    if (!device || !resource) return E_INVALIDARG;
    const auto memory = pc_compat::PhysicalMemoryAccount::GetPrimaryAccount();
    if (!memory) return S_FALSE;
    return memory->TagCommittedResource(device, resource, pc_compat::PhysicalMemoryPool::Upscaler,
                                        0ull, pc_compat::PhysicalBackingConsumer::Upscaler);
}
